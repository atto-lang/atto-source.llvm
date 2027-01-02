#include "NativeSourceRootV1.h"
#include "NativeIntArrayRegion.h"
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
#include "AttoDeployControlV1.h"
#include "AttoDeploySignatureV1.h"
#include "AttoDeployStoreV1.h"
#include "AttoImageFileV1.h"
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <dlfcn.h>
#include <sys/socket.h>
#endif
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
#include "AttoImageFileV1.h"
#include <cctype>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif
#include "AttoActorMemoryV1.hpp"
#include "AttoScheduleControlV1.h"
#include "AttoSourceActorUpgradeV1.h"
#include "AttoSourceThreadV1.h"
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
#include "AttoHostFileTextV1.hpp"
#include "AttoSourceFilesV1.h"
#endif
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
#include "EventSourcedCallsV1.hpp"
#include <filesystem>
#include <random>
#if defined(ATTO_SOURCE_EVENTLOG) && ATTO_SOURCE_EVENTLOG
#include "atto_eventlog_storage.hpp"
#endif
// The event-sourced actors that the compiler found in the program.
extern "C" const int64_t atto_event_sourced_program_count_v1;
extern "C" const atto::event_sourced_v1::Program *const atto_event_sourced_programs_v1[];
#endif
#if defined(ATTO_SOURCE_ENV) && ATTO_SOURCE_ENV
#include "AttoSourceEnvV1.h"
extern char **environ;
#endif
#include "NativeOresVM.h"
#include "NativeRecordRegion.h"
#include "NativeSourceActorReplyV1.h"
#include "NativeSourceBytesV1.hpp"
#include "NativeSourceMailActorsV1.h"
#include "NativeSourceMixedSelectV2.h"
#include "NativeSourcePipeV1.h"
#include "NativeSourceTcpOperationsV1.h"
#include "NativeSourceTcpV1.hpp"
#include "NativeSourceTransferV2.hpp"
#include "NativeStringRegion.h"
#include "NativeStringRegionInternal.h"
#include "NativeIntArrayRegion.h"
#include "SourceActorStringIngress.h"
#include <algorithm>
#include <array>
#include <tuple>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <shared_mutex>
#ifndef ATTO_SOURCE_SQLITE // 0 for a program inside an app that does not use it
#define ATTO_SOURCE_SQLITE 1
#endif
#if ATTO_SOURCE_SQLITE
#include <sqlite3.h>
#endif
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
constexpr size_t max_line = 65536;
constexpr size_t max_output_record = 1024 * 1024;
constexpr size_t max_local_actors = 128;
constexpr size_t max_tasks = 256; // of main and its tasks, at once
constexpr size_t max_kept_tasks = 4096; // the same, with those that ended and that nobody has awaited
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
constexpr bool has_mail_actors = true;
constexpr size_t max_actor_slots = 1024;
#else
constexpr bool has_mail_actors = false;
constexpr size_t max_actor_slots = max_local_actors;
#endif
constexpr size_t max_channel_capacity = 16384;
constexpr size_t max_channels = 65536; // of main and its tasks, at once; those of main live until it ends
constexpr size_t max_initial_bytes = 32 * 1024 * 1024;
constexpr size_t max_handles = 256;
constexpr size_t max_threads = 1024;
constexpr size_t max_thread_name = 15; // what Linux keeps
constexpr int64_t min_thread_stack = 256 * 1024, max_thread_stack = 1024 * 1024 * 1024;
constexpr uint64_t default_thread_stack = 4 * 1024 * 1024;
constexpr uint64_t tail_check_ns = 10000000;
constexpr uint64_t output_deadline_ns = 10000000000ull;
// How long cleanup may run once the process is ending.
constexpr uint64_t cleanup_deadline_ns = 5000000000ull;
constexpr uint64_t string_bytes = 64 * 1024 * 1024;
constexpr size_t string_handles = 65536;
constexpr int error_bad_text = EILSEQ;
constexpr int error_limit = EOVERFLOW;
constexpr int error_changed = ESTALE;
void require(bool condition) {
    if (!condition)
        std::abort();
}
uint64_t now_ns() {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        return atto_schedule_clock_ns();
#endif
    timespec value{};
    require(clock_gettime(CLOCK_MONOTONIC, &value) == 0);
    return uint64_t(value.tv_sec) * 1000000000ull + uint64_t(value.tv_nsec);
}
struct Failure {
    // The upper half names the class of a guest Error. Zero is plain Error.
    int64_t code = 0;
    std::string message;
    // The fields of a guest error class. Bit i of texts marks a text.
    struct Fields {
        int64_t shape = 0;
        std::vector<int64_t> scalars;
        std::vector<std::string> texts;
    };
    std::shared_ptr<const Fields> fields{};
};
// A guest Error record: its code word and message, then for a class with
// fields their count and text mask and the fields.
constexpr int64_t error_schema = 1 << 25;
constexpr int64_t error_has_fields = INT64_C(1) << 61;
constexpr int64_t error_first_field = 3, max_error_fields = 13;
Failure io_failure(int code, std::string_view operation) {
    return {code, std::string(operation) + ": " + std::strerror(code)};
}
class Fd {
    int value_ = -1;

  public:
    Fd() = default;
    explicit Fd(int value) : value_(value) {}
    ~Fd() {
        if (value_ >= 0)
            ::close(value_);
    }
    Fd(Fd &&other) noexcept : value_(std::exchange(other.value_, -1)) {}
    Fd &operator=(Fd &&other) noexcept {
        if (this != &other) {
            if (value_ >= 0)
                ::close(value_);
            value_ = std::exchange(other.value_, -1);
        }
        return *this;
    }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int get() const {
        return value_;
    }
    explicit operator bool() const {
        return value_ >= 0;
    }
};
// A relative path is beneath `folder`.
std::optional<std::string> absolute_path(std::string_view input, const std::string &folder) {
    if (input.empty() || input.find('\0') != std::string_view::npos || input.size() > 4096)
        return std::nullopt;
    std::string path(input);
    if (path.front() != '/') {
        if (folder.empty())
            return std::nullopt;
        path = folder + "/" + path;
    }
    std::string normalized;
    size_t index = 1;
    while (index <= path.size()) {
        const auto next = path.find('/', index);
        const auto end = next == std::string::npos ? path.size() : next;
        const auto part = std::string_view(path).substr(index, end - index);
        if (part == "..")
            return std::nullopt;
        if (!part.empty() && part != ".") {
            normalized += '/';
            normalized += part;
        }
        if (next == std::string::npos)
            break;
        index = next + 1;
    }
    if (normalized.empty())
        return std::nullopt;
#if defined(__APPLE__)
    // Darwin publishes these two OS-owned aliases at the root. Only they
    // are normalized; further path components remain no-follow.
    if (normalized == "/tmp" || normalized.rfind("/tmp/", 0) == 0 || normalized == "/var" ||
        normalized.rfind("/var/", 0) == 0)
        normalized = "/private" + normalized;
#endif
    return normalized;
}
Fd open_regular(std::string_view path, struct stat &info, Failure &failure) {
    Fd directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory) {
        failure = io_failure(errno, "open file root");
        return {};
    }
    size_t index = 1;
    while (index < path.size()) {
        const auto next = path.find('/', index);
        const bool final = next == std::string_view::npos;
        const auto part = path.substr(index, final ? path.size() - index : next - index);
        const std::string name(part);
        int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        if (!final)
            flags |= O_DIRECTORY;
        Fd opened(::openat(directory.get(), name.c_str(), flags));
        if (!opened) {
            failure = io_failure(errno, "open authorized file");
            return {};
        }
        if (final) {
            if (::fstat(opened.get(), &info) < 0) {
                failure = io_failure(errno, "stat file");
                return {};
            }
            if (!S_ISREG(info.st_mode)) {
                failure = io_failure(EINVAL, "expected regular file");
                return {};
            }
            return opened;
        }
        directory = std::move(opened);
        index = next + 1;
    }
    failure = io_failure(EINVAL, "invalid file path");
    return {};
}
bool same_file(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}
bool valid_text(std::string_view text) {
    return ores_source_actor_string_valid_utf8(text.data(), text.size());
}
std::optional<std::string> string_value(int64_t handle) {
    const char *data = nullptr;
    size_t size = 0;
    if (!ores_string_region_view(handle, &data, &size))
        return std::nullopt;
    return std::string(data, size);
}
int64_t publish_string(std::string_view text) {
    return ores_string_region_owned_copy(text.data(), text.size());
}
bool publish_failure(const Failure &failure, OresSourceErrorV1 &out) {
    const auto safe =
        valid_text(failure.message) ? std::string_view(failure.message) : std::string_view("host I/O failed");
    const auto message = publish_string(safe);
    if (!message)
        return false;
    out = {failure.code, message};
    if (!failure.fields)
        return true;
    // An error with fields is published as its whole record.
    const auto &fields = *failure.fields;
    std::array<int64_t, error_first_field + max_error_fields> record{failure.code, message, fields.shape};
    size_t count = error_first_field;
    for (size_t i = 0; i < fields.scalars.size(); ++i) {
        auto value = fields.scalars[i];
        if ((fields.shape >> 8) & (INT64_C(1) << i)) {
            value = publish_string(fields.texts[static_cast<size_t>(value)]);
            if (!value)
                return false;
        }
        record[count++] = value;
    }
    out.message = ores_record_new(error_schema, static_cast<int64_t>(count), record.data());
    return out.message != 0;
}
// A guest Error, read while its region is attached.
std::optional<Failure> guest_failure(int64_t error) {
    auto message = string_value(ores_record_get(error, error_schema, 1));
    if (!message)
        return std::nullopt;
    Failure failure{ores_record_get(error, error_schema, 0), std::move(*message)};
    if (!(failure.code & error_has_fields))
        return failure;
    auto fields = std::make_shared<Failure::Fields>();
    fields->shape = ores_record_get(error, error_schema, 2);
    const auto count = fields->shape & 0xff;
    if (count > max_error_fields)
        return std::nullopt;
    for (int64_t i = 0; i < count; ++i) {
        auto value = ores_record_get(error, error_schema, error_first_field + i);
        if ((fields->shape >> 8) & (INT64_C(1) << i)) {
            auto text = string_value(value);
            if (!text)
                return std::nullopt;
            value = static_cast<int64_t>(fields->texts.size());
            fields->texts.push_back(std::move(*text));
        }
        fields->scalars.push_back(value);
    }
    failure.fields = std::move(fields);
    return failure;
}
// Cancellation resumes a frame with cleanup once, at the point where it is
// suspended, and the guest takes that point's failure edge. Its cleanup then
// runs like any other code of the frame and may suspend.
struct Unwinding {
    bool has_cleanup = false; // the frame asked, so cancelling it runs cleanup
    bool active = false;      // cancelled once and running its cleanup
    bool deliver = false;     // the next entry takes the failure edge
    bool failed = false;      // a panic ended the cleanup
    int64_t scope = 0;        // the `task scope` that stopped this frame, if one did
    bool at_once = false;     // the wait began after a task of the scope had failed
    uint32_t depth = 0;       // how many cleanups were running when it began
    uint32_t cleanups = 0;    // how many are running now, one inside the other
    // A cancellation began the cleanup, or the body came to one by itself. Either
    // one ends before the frame is cancelled.
    bool cleans() const { return active || cleanups; }
};
// Saved frames of recursive suspending functions. The buffer belongs to one
// root or task and comes from its actor's heap when it has one.
struct FrameStack {
    char *data = nullptr;
    size_t capacity = 0, used = 0;
    uint32_t block = 0; // where the buffer is in its actor's heap
};
constexpr size_t max_frame_stack = 64 * 1024 * 1024;
struct LineResult {
    int kind = ORES_SOURCE_LINE_VALUE;
    size_t ordinal = 0;
    std::string text;
    Failure error;
};
struct Stream {
    int64_t owner_task = 0, lease = 0;
    bool stdin_stream = false;
    int process_fd = -1;
    Fd file;
    std::string path;
    struct stat identity{};
    off_t offset = 0;
    off_t observed_size = 0;
    std::string buffer;
    std::vector<std::string> initial;
    bool initial_released = false;
    bool eof = false;
    std::optional<Failure> failed;
    int fd() const {
        return stdin_stream ? process_fd : file.get();
    }
};
struct StreamLease {
    int64_t stream = 0, owner_task = 0;
    size_t max_bytes = max_line;
    bool credit = false;
};
struct Plan {
    std::vector<int64_t> streams;
    size_t cursor = 0;
    int64_t owner_task = 0;
};
#if ATTO_SOURCE_SQLITE
struct Database {
    sqlite3 *connection = nullptr;
    uint64_t deadline = 0;
    std::atomic<int> *cancellation = nullptr;
    ~Database() {
        if (connection)
            sqlite3_close_v2(connection);
    }
};
struct Statement {
    sqlite3_stmt *statement = nullptr;
    int64_t connection = 0;
    bool row = false, done = false;
    ~Statement() {
        if (statement)
            sqlite3_finalize(statement);
    }
};
#endif
enum class PendingKind {
    none,
    read,
    write,
    actor_spawn,
    actor_request,
    actor_done,
    task_join,
    channel_read,
    channel_write,
    mixed_select,
    task_scope,
    task_children,
    pipe_graph,
    pipe_emit,
    pipe_retire,
    net_listen,
    net_accept,
    net_port,
    net_read,
    net_write,
    net_close,
    sleep,
    mail_drain,
    thread_join,
    file
};
struct Pending {
    PendingKind kind = PendingKind::none;
    int64_t pc = 0, stream = 0, plan = 0, future = 0, owner_task = 0;
    size_t max_read_bytes = max_line;
    std::vector<int64_t> inline_streams;
    size_t inline_cursor = 0;
    std::optional<LineResult> line;
    std::optional<ores::source_transfer::FrozenValue> value;
    std::vector<OresSourceSelectArmV2> mixed_arms;
    size_t mixed_ordinal = 0;
    int fd = -1;
    std::string output;
    size_t offset = 0;
    uint64_t deadline = 0;
    bool completed = false;
    std::optional<Failure> write_error;
    int64_t net_handle = 0, net_result = 0;
    ores::source_bytes::Storage network_bytes;
    uint64_t order = 0; // its place among all who wait for channels
};
// What the program may reach beneath the folder it was started in: paths and
// "*", one per line.
struct FileGrants {
    std::string root, allow_read, allow_write, deny_read, deny_write;
};
// Which environment variables the program may read: names, and "PREFIX*".
struct EnvGrants {
    std::vector<std::string> allow, deny;
};
struct ProcessOptions {
    size_t carriers = 4;
    size_t threads = 0; // how many native threads may run at once
    size_t isolated_actors = 64; // how many may live at once; each has a carrier of its own
    size_t workers_max_children = max_local_actors;
    bool require_explicit_supervisor = false;
    std::optional<std::string> workers_receipt;
    std::vector<std::string> arguments;
    std::set<std::string> allowed_paths, denied_paths;
    FileGrants files;
    // The files with the events of event-sourced actors, or the folders that name their computers.
    std::vector<std::string> journals;
    EnvGrants env;
    std::vector<std::string> network_listen_grants;
    int actor_control = -1; // the operator's end of actor hot upgrade
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    const char *schedule_plan = nullptr, *schedule_trace = nullptr;
#endif
    uint64_t actor_drain_ns = 30000000000ull; // how long suspended receives may hold up a migration
    bool actor_drain_cancel = false; // cancel them then, instead of keeping the old code
    std::string actor_deploy_socket, actor_deploy_service, actor_store, actor_deploy_trust; // the endpoint of `atto deploy`
    size_t actor_heap_bytes = atto::runtime::ActorMemory::limit, actor_heaps_total_bytes = 0; // 0: no limit
    size_t actor_mailbox_bytes = 0; // 0: no limit
    // How long, and for how many receives, new code has to run before an actor gives up its state from before the upgrade. Both 0: it is not kept.
    uint64_t actor_trial_ns = 60000000000ull, actor_trial_receives = 100;
    uint64_t actor_confirm_ns = 10000000000ull;   // when a start on stored versions counts as a good one
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    int actor_events = -1; // the file for what actors did
    std::string actor_events_program; // the digest of this program's file
#endif
};
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
std::string mail_program_sha256();
#endif
std::string working_folder() {
    std::array<char, 4096> current{};
    return ::getcwd(current.data(), current.size()) ? std::string(current.data()) : std::string();
}
// A list as in --allow-read=data,out/report.txt. Without one, everything.
void grant_files(ProcessOptions &options, std::string &lines, std::string_view list, std::set<std::string> *paths) {
    for (size_t at = 0;;) {
        const auto comma = list.find(',', at);
        const auto part = list.substr(at, comma == std::string_view::npos ? comma : comma - at);
        const auto path = part == "." ? options.files.root : absolute_path(part, options.files.root).value_or("");
        if (path.empty())
            throw std::runtime_error("a file permission needs paths without \"..\", and commas only between them");
        if (paths) {
            if (paths->size() == max_handles)
                throw std::runtime_error("too many file permissions");
            paths->insert(path);
        }
        const auto beneath = options.files.root == "/" ? options.files.root : options.files.root + "/";
        std::string line;
        if (path == options.files.root)
            line = "*";
        else if (path.compare(0, beneath.size(), beneath) == 0)
            line = path.substr(beneath.size());
        if (!line.empty()) // else it is outside the working folder, where std.fs reaches nothing anyway
            lines += (lines.empty() ? "" : "\n") + line;
        if (comma == std::string_view::npos)
            break;
        at = comma + 1;
    }
}
bool env_name(std::string_view name) {
    const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    return !name.empty() && name.size() <= 128 && letter(name[0]) &&
           std::all_of(name.begin(), name.end(), [&](char c) { return letter(c) || (c >= '0' && c <= '9'); });
}
// A list as in --allow-env=HOME,APP_*.
void grant_env(std::vector<std::string> &scopes, std::string_view list) {
    for (size_t at = 0;;) {
        const auto comma = list.find(',', at);
        const auto scope = list.substr(at, comma == std::string_view::npos ? comma : comma - at);
        const auto prefix = scope.substr(0, scope.size() - (!scope.empty() && scope.back() == '*'));
        if (scope != "*" && !env_name(prefix))
            throw std::runtime_error("an environment permission needs names such as HOME or APP_*, and commas only between them");
        if (scopes.size() == max_handles)
            throw std::runtime_error("too many environment permissions");
        scopes.emplace_back(scope);
        if (comma == std::string_view::npos)
            break;
        at = comma + 1;
    }
}
ProcessOptions options(int argc, char **argv, std::string folder = working_folder()) {
    ProcessOptions result;
    result.files.root = std::move(folder);
    if (const char *strict = std::getenv("ATTO_REQUIRE_EXPLICIT_SUPERVISOR")) {
        const std::string_view value(strict);
        if (value != "0" && value != "1")
            throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_REQUIRE_EXPLICIT_SUPERVISOR");
        result.require_explicit_supervisor = value == "1";
    }
    if (const char *quota = std::getenv("ATTO_WORKERS_MAX_CHILDREN")) {
        if (quota[0] < '1' || quota[0] > '9')
            throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_WORKERS_MAX_CHILDREN");
        size_t parsed = 0;
        for (const char c : std::string_view(quota)) {
            if (c < '0' || c > '9' || (parsed = parsed * 10 + static_cast<size_t>(c - '0')) > max_local_actors)
                throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_WORKERS_MAX_CHILDREN");
        }
        if (!parsed)
            throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_WORKERS_MAX_CHILDREN");
        result.workers_max_children = parsed;
    }
    if (const char *receipt = std::getenv("ATTO_WORKERS_RECEIPT")) {
        if (receipt[0] != '/')
            throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_WORKERS_RECEIPT");
        result.workers_receipt = absolute_path(receipt, working_folder());
        if (!result.workers_receipt)
            throw std::runtime_error("E_SPAWN_POLICY: invalid ATTO_WORKERS_RECEIPT");
    }
    int i = 1;
    for (; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--") {
            ++i;
            break;
        }
        if ((arg == "--allow-read" && i + 1 < argc) || arg.rfind("--allow-read=", 0) == 0) {
            grant_files(result, result.files.allow_read, arg == "--allow-read" ? std::string_view(argv[++i]) : arg.substr(13),
                        &result.allowed_paths);
        } else if (arg.rfind("--allow-write=", 0) == 0) {
            grant_files(result, result.files.allow_write, arg.substr(14), nullptr);
        } else if (arg.rfind("--deny-read=", 0) == 0) {
            grant_files(result, result.files.deny_read, arg.substr(12), &result.denied_paths);
        } else if (arg.rfind("--deny-write=", 0) == 0) {
            grant_files(result, result.files.deny_write, arg.substr(13), nullptr);
        } else if (arg == "--allow-write" || arg == "--deny-read" || arg == "--deny-write") {
            auto &files = result.files;
            (arg == "--allow-write" ? files.allow_write : arg == "--deny-read" ? files.deny_read : files.deny_write) = "*";
            if (arg == "--deny-read")
                result.denied_paths.insert("/");
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
        } else if (arg == "--journal" && i + 1 < argc) {
            const auto path = absolute_path(argv[++i], working_folder());
            if (!path)
                throw std::runtime_error("--journal needs the path of a file or folder");
            result.journals.push_back(*path);
#endif
        } else if (arg.rfind("--allow-env=", 0) == 0) {
            grant_env(result.env.allow, arg.substr(12));
        } else if (arg.rfind("--deny-env=", 0) == 0) {
            grant_env(result.env.deny, arg.substr(11));
        } else if (arg == "--allow-env" || arg == "--deny-env") {
            (arg == "--allow-env" ? result.env.allow : result.env.deny) = {"*"};
        } else if (arg.rfind("--allow-net-listen=", 0) == 0) {
            if (result.network_listen_grants.size() >= 64)
                throw std::runtime_error("too many TCP listen grants");
            result.network_listen_grants.emplace_back(arg.substr(19));
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
        } else if (arg == "--schedule-plan" && i + 1 < argc) {
            result.schedule_plan = argv[++i];
        } else if (arg == "--schedule-trace" && i + 1 < argc) {
            result.schedule_trace = argv[++i];
#endif
        } else if (arg == "--carriers" && i + 1 < argc) {
            const auto raw = std::string(argv[++i]);
            size_t end = 0;
            const auto n = std::stoul(raw, &end);
            if (end != raw.size() || !n || n > 64)
                throw std::runtime_error("invalid carrier count");
            result.carriers = n;
        } else if ((arg == "--actor-heap-bytes" || arg == "--actor-heaps-total-bytes" || arg == "--actor-mailbox-bytes") && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            size_t bytes = 0;
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), bytes);
            if (code != std::errc{} || end != raw.data() + raw.size() || !bytes)
                throw std::runtime_error("invalid " + std::string(arg));
            (arg == "--actor-heap-bytes" ? result.actor_heap_bytes
                : arg == "--actor-mailbox-bytes" ? result.actor_mailbox_bytes : result.actor_heaps_total_bytes) = bytes;
        } else if (arg == "--threads" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), result.threads);
            if (code != std::errc{} || end != raw.data() + raw.size() || result.threads > max_threads)
                throw std::runtime_error("invalid thread limit");
        } else if (arg == "--isolated-actors" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), result.isolated_actors);
            if (code != std::errc{} || end != raw.data() + raw.size() || result.isolated_actors > max_actor_slots)
                throw std::runtime_error("invalid isolated actor limit");
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
        } else if (arg == "--actor-events" && i + 1 < argc && result.actor_events < 0) {
            // Before the guest runs: nothing here can fail a finished program, and the
            // program's file is still the one that was started.
            result.actor_events_program = mail_program_sha256();
            result.actor_events = ::open(argv[++i], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (result.actor_events < 0)
                throw std::runtime_error("--actor-events needs the path of a new file");
#endif
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
        } else if (arg == "--actor-control-fd" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), result.actor_control);
            if (code != std::errc{} || end != raw.data() + raw.size() || result.actor_control < 3)
                throw std::runtime_error("invalid --actor-control-fd");
        } else if (arg == "--actor-drain-ms" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            uint64_t ms = 0;
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), ms);
            if (code != std::errc{} || end != raw.data() + raw.size() || !ms || ms > 3600000)
                throw std::runtime_error("invalid --actor-drain-ms");
            result.actor_drain_ns = ms * 1000000;
        } else if (arg == "--actor-drain-policy" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            if (raw != "cancel" && raw != "roll-back")
                throw std::runtime_error("--actor-drain-policy is cancel or roll-back");
            result.actor_drain_cancel = raw == "cancel";
        } else if ((arg == "--actor-trial-ms" || arg == "--actor-trial-receives") && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            uint64_t value = 0;
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
            if (code != std::errc{} || end != raw.data() + raw.size() || value > 86400000)
                throw std::runtime_error("invalid " + std::string(arg));
            if (arg == "--actor-trial-ms")
                result.actor_trial_ns = value * 1000000;
            else
                result.actor_trial_receives = value;
        } else if (arg == "--actor-control-socket" && i + 1 < argc && argv[i + 1][0]) {
            result.actor_deploy_socket = argv[++i];
        } else if (arg == "--actor-control-service" && i + 1 < argc && argv[i + 1][0]) {
            result.actor_deploy_service = argv[++i];
        } else if (arg == "--actor-store" && i + 1 < argc && argv[i + 1][0]) {
            result.actor_store = argv[++i];
        } else if (arg == "--actor-control-trust" && i + 1 < argc && argv[i + 1][0]) {
            result.actor_deploy_trust = argv[++i];
        } else if (arg == "--actor-confirm-ms" && i + 1 < argc) {
            const std::string_view raw(argv[++i]);
            uint64_t ms = 0;
            const auto [end, code] = std::from_chars(raw.data(), raw.data() + raw.size(), ms);
            if (code != std::errc{} || end != raw.data() + raw.size() || !ms || ms > 86400000)
                throw std::runtime_error("invalid --actor-confirm-ms");
            result.actor_confirm_ns = ms * 1000000;
#endif
        } else
            throw std::runtime_error(
                "source launcher expects --allow-read=PATHS, --allow-write=PATHS, --allow-env=NAMES, --carriers N, --threads N, then -- guest arguments");
    }
    for (; i < argc; ++i) {
        const auto text = std::string_view(argv[i]);
        if (result.arguments.size() == 1024 || text.size() > max_line || !valid_text(text))
            throw std::runtime_error("invalid guest argument");
        result.arguments.emplace_back(text);
    }
    // Two operators would undo each other's rollouts.
    const int operators = (result.actor_control >= 0) + !result.actor_deploy_socket.empty() + !result.actor_deploy_service.empty();
    if (operators > 1)
        throw std::runtime_error("use one of --actor-control-fd, --actor-control-socket and --actor-control-service");
    if (!result.actor_store.empty() && (!operators || result.actor_control >= 0))
        throw std::runtime_error("--actor-store needs --actor-control-socket or --actor-control-service");
    // Nor can --actor-control-fd carry a signature, so it must not be open next to trusted keys.
    if (!result.actor_deploy_trust.empty() && (!operators || result.actor_control >= 0))
        throw std::runtime_error("--actor-control-trust needs --actor-control-socket or --actor-control-service");
    if (!atto::runtime::ActorMemory::set_limits(result.actor_heap_bytes, result.actor_heaps_total_bytes))
        throw std::runtime_error("--actor-heap-bytes takes " + std::to_string(atto::runtime::ActorMemory::least) + " to " +
                                 std::to_string(atto::runtime::ActorMemory::limit) +
                                 ", and --actor-heaps-total-bytes at least the smaller of these");
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (result.schedule_plan || result.schedule_trace) {
        if (!atto_schedule_open(result.schedule_plan, result.schedule_trace))
            throw std::runtime_error("invalid --schedule-plan or --schedule-trace");
    }
    if (atto_schedule_active())
        result.carriers = 1; // also for a run that the run server started
#endif
    return result;
}
} // namespace

namespace {
struct TransferValue {
    OresSourceValueShapeV1 shape{};
    std::array<int64_t, 16> fields{};
    std::array<std::string, 16> strings{};
};
struct Request {
    uint64_t deadline = 0;
    bool timed_out = false;
    bool overdue() const { return deadline && now_ns() >= deadline; }
    int64_t id = 0, caller_task = 0, actor = 0;
    uint64_t sequence = 0;
    TransferValue payload;
    std::optional<TransferValue> reply;
    uint64_t protocol = 0;
    const OresSourceValueLayoutV2 *reply_layout = nullptr; // in the code of the caller or of a request actor
    std::optional<ores::source_transfer::FrozenValue> payload_v2, reply_v2;
    std::optional<Failure> error;
    int64_t error_phase = 0;
    bool started = false, completed = false, abandoned = false, pipe = false;
    OresNativeWakeTicket waiter{};
};
#include "AttoSourceActorEventsV1.inc"
struct MailActor;
struct MailImage;
struct MailRollout;
struct MailComparison;
// What the actors of one type gave up because they were late to change their code.
struct MailLosses {
    uint64_t receives = 0, messages = 0;
};
struct LocalActor;
struct MailType;
// What a receive owes to whoever sent a request: one outcome. It moves with the
// message and then with the receive. Dropped anywhere, for whatever reason, it
// tells the caller that no answer comes, so nobody can forget a caller.
class MailAnswer {
public:
    using Lost = std::pair<int64_t, const char *>;
    MailAnswer() = default;
    MailAnswer(OresSourceRootContextV1 &context, int64_t request) : context_(&context), request_(request) {}
    MailAnswer(MailAnswer &&other) noexcept
        : why(other.why), context_(std::exchange(other.context_, nullptr)), request_(other.request_) {}
    MailAnswer &operator=(MailAnswer &&other) noexcept {
        if (this != &other) {
            drop();
            why = other.why;
            context_ = std::exchange(other.context_, nullptr);
            request_ = other.request_;
        }
        return *this;
    }
    ~MailAnswer() { drop(); }
    // The caller has its outcome from elsewhere.
    int64_t take() { return std::exchange(context_, nullptr) ? request_ : 0; }
    const char *why = "actor stopped";

private:
    void drop() noexcept;
    OresSourceRootContextV1 *context_ = nullptr;
    int64_t request_ = 0;
};
struct MailMessage {
    MailAnswer answer{}; // of a request
    uint64_t sequence = 0, ordinal = 0;
    const MailType *type = nullptr; // what it was sent as; only in a program that takes upgrades
    ores::source_transfer::FrozenValue payload;
    size_t bytes = 0; // what it counts in the mailbox
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    const MailImage *image = nullptr; // the sender's code, which lives until the message is published
    uint64_t site = 0;                // as MailEvent::site
#endif
};
// A send of the running turn. The target already counts it, so its room is
// reserved, but the message is published only when the turn commits.
struct MailOutgoing {
    LocalActor *target = nullptr;
    MailMessage message;
};
struct ActorPool;
struct LocalActor {
    std::shared_ptr<MailActor> mail; // a general actor; the other profiles leave it empty
    std::vector<MailOutgoing> outbox; // lane state: sends of the running turn
    ores::source_bytes::Region bytes;
    OresNativeActorRef ref{};
    bool isolated = false;
    std::shared_ptr<ActorPool> pool; // of an isolated actor until its carrier is gone; guarded by mailbox_mutex
    int64_t id = 0, owner_task = 0;
    const OresSourceGenericActorDescriptorV1 *descriptor = nullptr;
    std::shared_ptr<void> lease; // keeps the actor image loaded that a request actor's code is in
    bool stopped = false, under_workers = false;
    uint64_t terminal_kind = ORES_NATIVE_CONTROL_STOPPED;
    uint64_t terminal_correlation = 0;
    bool terminal_finalized = false, terminal_published = false, terminal_delivered = false;
    const OresSourceGenericActorDescriptorV2 *descriptor_v2 = nullptr;
    const OresSourcePipeActorDescriptorV1 *descriptor_pipe = nullptr;
    int64_t graph = 0, pipe_mail = 0;
    size_t stage_index = 0;
    bool pipe_busy = false, pipe_cancelled = false, stop_requested = false, scratch_records = false, scratch_strings = false, scratch_arrays = false;
    uint64_t pipe_generation = 0;
    Pending pipe_pending;
    OresNativeRetainedDataTicket pipe_retained{};
    OresNativeWakeTicket pipe_ticket{};
    std::set<int64_t> actor_authority;
    std::vector<ores::source_transfer::FrozenValue> init_values;
    bool prepared = false, initialized = false, init_completed = false, spawn_consumed = false, retired = false;
    bool termination_failed = false;
    std::optional<Failure> init_error;
    std::optional<Failure> end_error; // why a general actor failed for good
    OresNativeWakeTicket init_waiter{};
    OresRecordRegionRootHolder *records = nullptr;
    OresDetachedStringRegion *strings = nullptr;
    OresSourceValueAccessV2 access{};
    void *storage = nullptr;
    uint64_t storage_size = 0, storage_alignment = 0;
#if ATTO_SOURCE_SQLITE
    std::map<int64_t, std::unique_ptr<Database>> connections;
    std::map<int64_t, std::unique_ptr<Statement>> statements;
#endif
};
struct PipeEdge {
    size_t capacity = 0;
    std::deque<ores::source_transfer::FrozenValue> queue;
};
struct PipeGraph {
    int64_t id = 0, owner_task = 0, stream = 0;
    std::vector<int64_t> stages;
    std::vector<PipeEdge> edges;
    std::optional<Failure> error;
    OresNativeWakeTicket waiter{};
    bool input_eof = false, completed = false, consumed = false, stdin_wait = false, stdout_wait = false;
    std::string output;
    size_t output_offset = 0;
};
struct TaskScope {
    int64_t owner_task = 0;
    std::set<int64_t> children;
    bool finishing = false;
    OresNativeWakeTicket waiter{};
    // A `task scope` block of the source, and what its first failed child left.
    bool block = false, cancelling = false, stopped = false;
    bool failed = false, raised = false, panicked = false;
    std::optional<Failure> failure;
    uint32_t depth = 0; // how many cleanups were running when it was opened
    Unwinding outer{};  // what the frame was doing when this scope stopped it
};
struct LocalChannel {
    OresSourceValueLayoutV2 layout{};
    size_t capacity = 0;
    int64_t owner_task = 0;
    bool closed = false, owner_retired = false;
    bool shared = false;     // somebody else than its owner may have it
    bool main_holds = false; // main got it from a task, and may use it until the end
    bool once = false; // it was handed to a task for one value, and goes when that is read
    std::deque<ores::source_transfer::FrozenValue> values;
    std::deque<int64_t> started_reads, started_writes; // operations that `nb` started, in that order
};
struct TaskCapture {
    int64_t value = 0;
    std::optional<std::string> text;
};
} // namespace
struct OresSourceGenericActorContextV1 {
    OresSourceRootContextV1 *owner = nullptr;
    LocalActor *actor = nullptr;
    Request *request = nullptr;
};
struct OresSourceTaskContextV1 {
    ores::source_bytes::Region bytes;
    OresSourceRootContextV1 *owner = nullptr;
    LocalActor *home = nullptr; // the general actor whose lane and heap own this frame
    const MailImage *image = nullptr; // the code a general actor's frame runs; its MailFrame holds the lease
    int64_t id = 0, owner_task = 0, scope_id = 0;
    std::vector<int64_t> scope_stack;
    std::map<int64_t, TaskScope> own_scopes; // the `task scope` blocks of a general actor's frame
    OresSourceTaskInitV1 init = nullptr;
    OresSourceTaskResumeV1 resume = nullptr;
    OresSourceTaskRetireV1 retire = nullptr;
    std::vector<TaskCapture> captures;
    std::set<int64_t> actor_authority, channel_authority;
    OresSourceValueShapeV1 result_shape{};
    std::optional<TransferValue> result;
    std::optional<Failure> error;
    std::optional<Failure> operation_failure;
    // What the guest threw or raised, kept until its descendants are gone.
    std::optional<Failure> guest_error;
    bool raised = false, panicked = false, stopped = false;
    bool deferred_completion = false, deferred_success = false;
    int64_t deferred_value = 0;
    OresDetachedStringRegion *strings = nullptr;
    OresRecordRegionRootHolder *records = nullptr;
    void *storage = nullptr;
    FrameStack frames;
    uint64_t storage_size = 0, storage_alignment = 0, generation = 0;
    uint32_t storage_block = 0; // where an actor's frame is in its own heap
    Pending pending;
    bool started = false, completed = false, scratch = false, cancelled = false, guest_prepared = false;
    bool result_discarded = false;
    bool kept = false;  // the program stored it, so its result outlives its scope
    bool heard = false; // a scope has passed its failure on
    bool operation = false; // a started channel operation or a watch, which never has a turn
    std::vector<int64_t> watched;  // the Futures of a watch
    std::vector<int64_t> given_by; // the tasks that this Future went through before its owner, first to last
    bool in_cleanup = false; // a cleanup started it, so a signal to the process does not stop it
    Unwinding unwinding;
    MailFault fault; // the first one its guest named
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    MailWait wait; // of a receive or a hook
#endif
    OresSourceTaskPrepareV2 prepare_v2 = nullptr;
    std::optional<OresSourceValueLayoutV2> result_layout;
    std::optional<ores::source_transfer::FrozenValue> result_v2;
    OresSourceValueAccessV2 access{};
#if ATTO_SOURCE_SQLITE
    std::map<int64_t, std::unique_ptr<Database>> connections;
    std::map<int64_t, std::unique_ptr<Statement>> statements;
#endif
    OresNativeWakeTicket ticket{}, waiter{}, children_waiter{};
};
enum class ThreadState { created, running, finished, ended };
struct AttoSourceThreadV1 {
    // Keeps an actor image loaded while its code runs here. First, so that it
    // is released after the values that point into the image.
    std::shared_ptr<void> lease;
    OresSourceRootContextV1 *owner = nullptr;
    int64_t owner_task = 0;
    AttoSourceThreadDescriptorV1 code{};
    ores::source_transfer::FrozenValue argument;
    bool argument_taken = false;
    std::optional<ores::source_transfer::FrozenValue> result;
    std::optional<Failure> error; // why it cannot start, or how it ended
    std::string name;
    uint64_t stack_bytes = default_thread_stack;
    ThreadState state = ThreadState::created;
    bool discarded = false;
    pthread_t system{};
    OresNativeWakeTicket waiter{};
};
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
using FileOutcome = atto::runtime::files::Outcome;
struct FileWork {
    bool write = false, actors = false;
    std::string path, text;
    FileOutcome outcome;
    bool done = false, abandoned = false; // abandoned: nobody waits for it any more
    OresNativeWakeTicket waiter{};
    std::optional<std::chrono::steady_clock::time_point> give_up; // set when another program has the actor
};
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
struct Journal {
    explicit Journal(const std::vector<std::string> &paths)
        : stores(open(paths)), calls(all(), atto_event_sourced_programs_v1, static_cast<size_t>(atto_event_sourced_program_count_v1)) {
        // Another program can do the same now, or has ended without letting go.
        for (const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(12);;) {
            try {
                calls.journals().number();
                break;
            } catch (const atto::event_sourced_v1::Error &error) {
                const std::string_view code = error.what();
                if ((code != "HELD" && code != "STALE_EPOCH") || std::chrono::steady_clock::now() > give_up)
                    throw;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    static std::vector<std::unique_ptr<atto::event_sourced_v1::Storage>> open(const std::vector<std::string> &paths) {
        std::vector<std::unique_ptr<atto::event_sourced_v1::Storage>> out;
        for (const auto &path : paths) {
            try {
                out.push_back(open(path));
            } catch (const atto::event_sourced_v1::Error &error) {
                throw std::runtime_error("cannot open the journal " + path + ": " + error.what());
            }
        }
        return out;
    }
    std::vector<atto::event_sourced_v1::Storage *> all() const {
        std::vector<atto::event_sourced_v1::Storage *> out;
        for (const auto &one : stores)
            out.push_back(one.get());
        return out;
    }
    // A folder describes a journal on several computers, and a file is one on this computer.
    // The program does not renew its leases: it can still write after one has ended, until
    // another program takes the actor. So several programs can share the actors.
    static std::unique_ptr<atto::event_sourced_v1::Storage> open(const std::string &path) {
        std::error_code none;
        if (!std::filesystem::is_directory(path, none))
            return std::make_unique<atto::event_sourced_v1::Store>(path, "default", true);
#if defined(ATTO_SOURCE_EVENTLOG) && ATTO_SOURCE_EVENTLOG
        return std::make_unique<atto::event_sourced_v1::EventlogStorage>(path);
#else
        throw atto::event_sourced_v1::Error("it is a folder, and this program was built without ATTO_EVENTLOG, which a journal on several computers needs");
#endif
    }
    std::vector<std::unique_ptr<atto::event_sourced_v1::Storage>> stores;
    atto::event_sourced_v1::Calls calls;
};
#endif
struct Files { // guarded by mailbox_mutex, except for the broker and the journal
    atto_fs_broker broker{};
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    std::unique_ptr<Journal> journal;
#endif
    bool open = false, closing = false;
    std::map<int64_t, std::shared_ptr<FileWork>> works;
    std::deque<int64_t> queue;
    std::multimap<std::chrono::steady_clock::time_point, int64_t> later; // commands for actors that another program has
    std::condition_variable wake;
    std::thread thread;
};
#endif
struct OresSourceRootContextV1 {
    ores::source_bytes::Region bytes;
    ProcessOptions config;
    ores::source_tcp::Network network;
    std::array<int, 3> stdio{-1, -1, -1};
    OresNativeVM *vm = nullptr;
    OresNativeActorScheduler *scheduler = nullptr;
    OresNativeActorRef root{};
    // A separate runtime-owned CONTROL lane under the process root. It has
    // no guest descriptor, DATA inbox admission or actor-local guest state.
    OresNativeActorRef workers{};
    bool workers_terminal_delivered = false;
    OresNativeRetainedDataTicket retained{};
    OresNativeWakeTicket ticket{};
    uint64_t generation = 0;
    OresDetachedStringRegion *strings = nullptr;
    OresRecordRegionRootHolder *records = nullptr;
    void *storage = nullptr;
    uint64_t storage_size = 0, storage_alignment = 0;
    std::atomic<int64_t> next_handle{1};
    int64_t stdin_handle = 0;
    std::map<int64_t, Stream> streams;
    std::map<int64_t, StreamLease> stream_leases;
    std::map<int64_t, Plan> plans;
#if ATTO_SOURCE_SQLITE
    std::map<int64_t, std::unique_ptr<Database>> connections;
    std::map<int64_t, std::unique_ptr<Statement>> statements;
#endif
    Pending pending;
    // Requests that lost their answer. The callback in which that happened tells
    // their callers at its end. Declared before everything that holds an answer.
    std::mutex answers_mutex;
    std::vector<MailAnswer::Lost> lost_answers;
    std::mutex mailbox_mutex;
    std::vector<OresSourceGenericActorDescriptorV1> descriptors;
    std::vector<OresSourceGenericActorDescriptorV2> descriptors_v2;
    std::vector<OresSourcePipeActorDescriptorV1> pipe_descriptors;
    // The compiled program and the actor images loaded later. Declared before
    // the actors that hold leases on them. Only the host thread uses the list.
    std::vector<std::shared_ptr<MailImage>> mail_images;
    const MailImage *mail_program = nullptr;
    std::map<std::string, size_t> mail_types;
    // Message types by their contract text. Queued messages point to them, so they
    // outlive the images they came from.
    std::map<std::string, std::shared_ptr<const MailType>> mail_message_types;
    uint64_t mail_image_ids = 1;
    uint64_t mail_scarce_check = 0; // when to look again for states to give up; only for the host thread
    uint64_t mail_drain_check = UINT64_MAX; // no migration has to be given up before; guarded by mailbox_mutex
    std::map<size_t, std::shared_ptr<MailRollout>> mail_rollouts; // by actor type; guarded by mailbox_mutex
    std::map<size_t, std::shared_ptr<MailComparison>> mail_comparisons; // the same
    std::map<size_t, MailLosses> mail_losses;                     // the same
    std::map<int64_t, LocalActor> actors;
    std::vector<LocalActor *> supervised; // of those, the ones under `workers`; guarded by mailbox_mutex
    std::vector<LocalActor *> mail_ending; // general actors, the newest last, for the end of the program; the same
    // General actors by the task or turn that made them, until it ends; the same.
    std::map<int64_t, std::vector<LocalActor *>> mail_by_owner;
    LocalActor &add_actor(LocalActor &&entry) { // with its id; an entry stays until the program ends
        const auto id = entry.id;
        auto &actor = actors.emplace(id, std::move(entry)).first->second;
        if (actor.under_workers)
            supervised.push_back(&actor);
        if (actor.mail) {
            mail_ending.push_back(&actor);
            mail_by_owner[actor.owner_task].push_back(&actor);
        }
        return actor;
    }
    size_t mail_unspawned = 0; // reserved slots without a start
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    std::atomic<uint64_t> mail_event_sequence{0};
    MailEvents mail_events; // guarded by mailbox_mutex
    MailFault mail_fault;   // what main said about its failure; only its own turn uses it
    MailWait mail_wait;     // of main
    std::vector<MailUnloadedImage> mail_unloaded_images; // guarded by mailbox_mutex
#endif
    std::vector<LocalActor *> mail_slots;
    std::vector<LocalActor *> request_slots; // the request actor in each slot; guarded by mailbox_mutex
    // Slots of actors that have ended, oldest first, and of those the ones that
    // the scheduler has given back. Guarded by mailbox_mutex.
    std::deque<OresNativeActorRef> ended_slots;
    std::vector<size_t> free_slots;
    size_t mail_outstanding = 0; // accepted messages and start hooks not settled
    bool mail_failed = false;
    size_t mail_unhandled = 0; // messages dropped because main failed or the program was stopped
    OresNativeWakeTicket drain_waiter{};
    std::map<int64_t, std::unique_ptr<Request>> requests;
    std::map<int64_t, std::unique_ptr<OresSourceTaskContextV1>> tasks;
    std::map<int64_t, LocalChannel> channels;
    std::set<int64_t> orphan_channels; // those whose owner has ended, and that somebody else may have
    bool retired_channels = false; // whether one of them may be ready to go
    std::set<int64_t> started_channels; // those with started operations
    std::set<int64_t> watches;          // those that have not ended
    uint64_t channel_order = 0;
    std::map<int64_t, TaskScope> scopes;
    std::map<int64_t, std::unique_ptr<AttoSourceThreadV1>> threads;
    size_t running_threads = 0; // system threads that have not ended
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    Files files;
#endif
    std::map<int64_t, PipeGraph> pipe_graphs;
    std::vector<int64_t> scope_stack;
    // Several lanes write. Taken after mailbox_mutex, never before it.
    std::recursive_mutex output_mutex;
    std::map<int, int64_t> output_owners;
    size_t next_actor_slot = 1;
    // Isolated actors that have not ended, and their carriers, which end a little
    // later. Guarded by mailbox_mutex.
    size_t isolated_actors = 0, isolated_carriers = 0;
    uint64_t shared_domain = 0;  // fixed before the root runs
    std::shared_mutex pools_mutex; // taken last, and only around `pools`
    std::map<uint64_t, ActorPool *> pools; // by the domain of their references
    bool retiring = false, exit_set = false, scratch = false;
    int exit_code = 0;
    std::optional<Failure> terminal_failure;
    FrameStack frames;
    Unwinding unwinding;
    std::atomic<bool> cleanup_over{false}; // cleanup ran out of time
    std::atomic<int> cancellation{0};
    std::atomic<int> host_stop{0}; // the app around this program asks it to end
    std::mutex wake_mutex, finish_mutex;
    std::condition_variable finished;
    bool done = false;
    uint64_t guest_turns = 0, readiness_wakes = 0;
    explicit OresSourceRootContextV1(ProcessOptions opts) : config(std::move(opts)) {
        for (const auto &grant : config.network_listen_grants)
            if (!network.grant(grant))
                throw std::runtime_error("invalid TCP listen grant");
    }
    int64_t new_handle() {
        auto id = next_handle.load(std::memory_order_relaxed);
        for (;;) {
            if (id == INT64_MAX)
                throw std::runtime_error("source capability generation exhausted");
            if (next_handle.compare_exchange_weak(id, id + 1, std::memory_order_relaxed))
                return id;
        }
    }
};
namespace {
thread_local OresSourceRootContextV1 *active = nullptr;
thread_local OresSourceGenericActorContextV1 *active_actor = nullptr;
thread_local OresSourceTaskContextV1 *active_task = nullptr;
// A frame that runs its cleanup is not cancelled a second time.
template <typename Frame> bool cleaning(const OresSourceRootContextV1 &context, const Frame &frame) {
    return frame.unwinding.cleans() && !context.cleanup_over.load(std::memory_order_acquire);
}
template <typename Frame> bool begin_cleanup(const OresSourceRootContextV1 &context, Frame &frame) {
    if (!frame.unwinding.has_cleanup || frame.unwinding.cleans() || context.cleanup_over.load(std::memory_order_acquire))
        return false;
    frame.unwinding.depth = frame.unwinding.cleanups;
    return frame.unwinding.active = frame.unwinding.deliver = true;
}
// A cleanup started this task and may wait for it, also while the program ends.
bool cleanup_work(const OresSourceRootContextV1 &context, const OresSourceTaskContextV1 &task) {
    return task.in_cleanup && !context.cleanup_over.load(std::memory_order_acquire);
}
// The process is ending, and with it this task.
bool process_stops(const OresSourceRootContextV1 &context, const OresSourceTaskContextV1 &task) {
    return (context.retiring || context.cancellation.load(std::memory_order_acquire)) && !cleanup_work(context, task);
}
bool root_interrupted(const OresSourceRootContextV1 &context) {
    return context.cancellation.load(std::memory_order_acquire) && !cleaning(context, context);
}
bool task_may_operate(const OresSourceTaskContextV1 &task) {
    return !task.owner->retiring || cleaning(*task.owner, task) || cleanup_work(*task.owner, task);
}
OresSourceRootContextV1 *current(bool retirement = false) {
    if (!active || (!retirement && active->retiring) ||
        !ores_native_actor_scheduler_is_current_actor(active->scheduler, active->root))
        return nullptr;
    return active;
}
int32_t failure(const Failure &value, OresSourceErrorV1 *out) {
    if (!out)
        return ORES_SOURCE_OP_DENIED;
    OresSourceErrorV1 published{};
    if (!publish_failure(value, published))
        return ORES_SOURCE_OP_DENIED;
    *out = published;
    return ORES_SOURCE_OP_ERROR;
}
// Ignores case, as some file systems do.
bool denied(const std::set<std::string> &paths, const std::string &path) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    for (const auto &deny : paths) {
        if (deny == "/" ||
            (path.size() >= deny.size() && (path.size() == deny.size() || path[deny.size()] == '/') &&
             std::equal(deny.begin(), deny.end(), path.begin(), [&](char a, char b) { return lower(a) == lower(b); })))
            return true;
    }
    return false;
}
std::optional<std::string> authorized_path(OresSourceRootContextV1 &context, int64_t value, Failure &error) {
    const auto text = string_value(value);
    const auto path = text ? absolute_path(*text, context.config.files.root) : std::nullopt;
    if (!path || !context.config.allowed_paths.count(*path) || denied(context.config.denied_paths, *path)) {
        error = io_failure(EACCES, "file capability not authorized");
        return std::nullopt;
    }
    return path;
}
/* Tail seeding reads backwards to locate the last N complete lines, then
 * forwards over just that bounded region. The unfinished final suffix is
 * retained at the live cursor, where it can become complete later. */
bool seed_tail(Stream &stream, size_t window, Failure &error) {
    constexpr size_t chunk_size = 8192;
    std::array<char, chunk_size> bytes{};
    const off_t end = stream.identity.st_size;
    if (end < 0) {
        error = io_failure(EINVAL, "invalid tail size");
        return false;
    }
    off_t cursor = end, first = 0, complete_end = -1;
    size_t found = 0, scanned = 0, suffix = 0;
    while (cursor > 0 && found <= window) {
        const auto amount = std::min<off_t>(cursor, chunk_size);
        cursor -= amount;
        ssize_t count;
        do {
            count = ::pread(stream.fd(), bytes.data(), static_cast<size_t>(amount), cursor);
        } while (count < 0 && errno == EINTR);
        if (count != amount) {
            error = io_failure(count < 0 ? errno : error_changed, "tail changed during seed");
            return false;
        }
        for (ssize_t i = count; i > 0; --i) {
            if (++scanned > max_initial_bytes + max_line) {
                error = io_failure(error_limit, "tail seed budget");
                return false;
            }
            if (bytes[static_cast<size_t>(i - 1)] == '\n') {
                const off_t position = cursor + i;
                if (complete_end < 0)
                    complete_end = position;
                if (++found > window) {
                    first = position;
                    break;
                }
            } else if (complete_end < 0 && ++suffix > max_line) {
                error = io_failure(error_limit, "tail partial line exceeds limit");
                return false;
            }
        }
    }
    if (complete_end < 0)
        complete_end = 0;
    if (complete_end < first || static_cast<uint64_t>(complete_end - first) > max_initial_bytes) {
        error = io_failure(error_limit, "tail seed budget");
        return false;
    }
    std::string line;
    cursor = first;
    while (cursor < complete_end) {
        const size_t amount = static_cast<size_t>(std::min<off_t>(complete_end - cursor, chunk_size));
        ssize_t count;
        do {
            count = ::pread(stream.fd(), bytes.data(), amount, cursor);
        } while (count < 0 && errno == EINTR);
        if (count != static_cast<ssize_t>(amount)) {
            error = io_failure(count < 0 ? errno : error_changed, "tail seed short read");
            return false;
        }
        cursor += count;
        for (size_t i = 0; i < amount; ++i) {
            if (bytes[i] == '\n') {
                if (!valid_text(line)) {
                    error = io_failure(error_bad_text, "invalid UTF-8 log line");
                    return false;
                }
                stream.initial.push_back(std::move(line));
                line.clear();
            } else {
                if (line.size() == max_line) {
                    error = io_failure(error_limit, "tail line exceeds limit");
                    return false;
                }
                line += bytes[i];
            }
        }
    }
    if (!line.empty() || stream.initial.size() > window) {
        error = io_failure(error_changed, "tail seed boundary changed");
        return false;
    }
    struct stat after{};
    if (::fstat(stream.fd(), &after) < 0 || !same_file(after, stream.identity) || after.st_size < end) {
        error = io_failure(error_changed, "tail file truncated during seed");
        return false;
    }
    stream.offset = complete_end;
    stream.observed_size = end;
    return true;
}
LineResult line_error(Stream &stream, Failure error) {
    stream.failed = std::move(error);
    return {ORES_SOURCE_LINE_ERROR, 0, {}, *stream.failed};
}
std::optional<LineResult> poll_line(Stream &stream) {
    if (stream.failed)
        return LineResult{ORES_SOURCE_LINE_ERROR, 0, {}, *stream.failed};
    constexpr size_t chunk_size = 8192;
    for (unsigned attempts = 0; attempts < (max_line / chunk_size) + 2; ++attempts) {
        if (const auto newline = stream.buffer.find('\n'); newline != std::string::npos) {
            if (newline > max_line)
                return line_error(stream, io_failure(error_limit, "line exceeds limit"));
            std::string text = stream.buffer.substr(0, newline);
            stream.buffer.erase(0, newline + 1);
            if (!valid_text(text))
                return line_error(stream, io_failure(error_bad_text, "invalid UTF-8 line"));
            return LineResult{ORES_SOURCE_LINE_VALUE, 0, std::move(text), {}};
        }
        if (stream.buffer.size() > max_line)
            return line_error(stream, io_failure(error_limit, "line exceeds limit"));
        if (stream.eof) {
            if (!stream.buffer.empty()) {
                std::string text = std::move(stream.buffer);
                stream.buffer.clear();
                if (!valid_text(text))
                    return line_error(stream, io_failure(error_bad_text, "invalid UTF-8 final line"));
                return LineResult{ORES_SOURCE_LINE_VALUE, 0, std::move(text), {}};
            }
            return LineResult{ORES_SOURCE_LINE_EOF, 0, {}, {}};
        }
        std::array<char, chunk_size> bytes{};
        ssize_t count;
        if (stream.stdin_stream)
            count = ::read(stream.fd(), bytes.data(), bytes.size());
        else {
            struct stat current_info{}, path_info{};
            Failure error;
            auto reopened = open_regular(stream.path, path_info, error);
            if (!reopened || !same_file(path_info, stream.identity) ||
                ::fstat(stream.fd(), &current_info) < 0 || current_info.st_size < stream.observed_size ||
                current_info.st_size < stream.offset)
                return line_error(stream, io_failure(error_changed, "tail rotated or truncated"));
            stream.observed_size = current_info.st_size;
            if (stream.offset == current_info.st_size)
                return std::nullopt;
            count = ::pread(stream.fd(), bytes.data(), bytes.size(), stream.offset);
        }
        if (count < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return std::nullopt;
            return line_error(stream, io_failure(errno, "read line"));
        }
        if (!count) {
            if (!stream.stdin_stream)
                return std::nullopt;
            stream.eof = true;
            continue;
        }
        if (!stream.stdin_stream)
            stream.offset += count;
        stream.buffer.append(bytes.data(), static_cast<size_t>(count));
    }
    return std::nullopt;
}
bool valid_shape(const OresSourceValueShapeV1 &shape) {
    if (shape.reserved || shape.kind < ORES_SOURCE_VALUE_INT || shape.kind > ORES_SOURCE_VALUE_VOID)
        return false;
    if (shape.kind != ORES_SOURCE_VALUE_RECORD)
        return !shape.schema && !shape.fields && !shape.text_mask && !shape.bool_mask;
    if (shape.schema <= 0 || shape.fields > 16 || (shape.text_mask & shape.bool_mask))
        return false;
    const auto admitted = (UINT64_C(1) << shape.fields) - 1;
    return !((shape.text_mask | shape.bool_mask) & ~admitted);
}
bool snapshot(const OresSourceValueShapeV1 &shape, int64_t raw, TransferValue &out) {
    if (!valid_shape(shape))
        return false;
    TransferValue copy;
    copy.shape = shape;
    const bool record = shape.kind == ORES_SOURCE_VALUE_RECORD;
    if (record && ores_record_check_shape(raw, shape.schema, shape.fields))
        return false;
    const auto fields = record ? shape.fields : uint64_t(1);
    const auto texts = record ? shape.text_mask : uint64_t(shape.kind == ORES_SOURCE_VALUE_STRING);
    const auto bools = record ? shape.bool_mask : uint64_t(shape.kind == ORES_SOURCE_VALUE_BOOL);
    size_t total_bytes = 0;
    for (uint64_t i = 0; i < fields; ++i) {
        const auto value = record ? ores_record_get(raw, shape.schema, i) : raw;
        if (texts & (UINT64_C(1) << i)) {
            auto text = string_value(value);
            if (!text || text->size() > max_output_record - total_bytes || !valid_text(*text))
                return false;
            total_bytes += text->size();
            copy.strings[i] = std::move(*text);
        } else {
            if ((bools & (UINT64_C(1) << i)) && value != 0 && value != 1)
                return false;
            if (shape.kind == ORES_SOURCE_VALUE_VOID && value != 0)
                return false;
            copy.fields[i] = value;
        }
    }
    out = std::move(copy);
    return true;
}
bool materialize(const TransferValue &value, int64_t &out) {
    const bool record = value.shape.kind == ORES_SOURCE_VALUE_RECORD;
    const auto fields = record ? value.shape.fields : uint64_t(1);
    const auto texts = record ? value.shape.text_mask : uint64_t(value.shape.kind == ORES_SOURCE_VALUE_STRING);
    auto restored = value.fields;
    for (uint64_t i = 0; i < fields; ++i) {
        if (texts & (UINT64_C(1) << i)) {
            restored[i] = publish_string(value.strings[i]);
            if (!restored[i])
                return false;
        }
    }
    out = record ? ores_record_new(value.shape.schema, fields, restored.data()) : restored[0];
    return !record || out != 0;
}
// The request actors of the program or of a loaded image.
[[maybe_unused]] bool read_descriptors(uint64_t count, decltype(&oreslang_source_actor_descriptor_v2) describe,
                                       std::vector<OresSourceGenericActorDescriptorV2> &out) {
    if (count > max_local_actors)
        return false;
    std::set<std::string> names;
    for (uint64_t i = 0; i < count; ++i) {
        OresSourceGenericActorDescriptorV2 descriptor{};
        if (!describe(i, sizeof descriptor, &descriptor) ||
            descriptor.abi_version != ORES_SOURCE_ACTOR_ABI_V2 || descriptor.struct_size != sizeof descriptor ||
            !descriptor.name_utf8 || !descriptor.name_bytes || descriptor.name_bytes > 1024 ||
            !descriptor.protocols || !descriptor.protocol_count || descriptor.protocol_count > 64 ||
            descriptor.init_count > 16 || (descriptor.init_count && (!descriptor.init || !descriptor.init_shapes)) ||
            descriptor.unary > 1 || descriptor.serial > (ATTO_SOURCE_ACTOR_SERIAL_V2 | ATTO_SOURCE_ACTOR_CONVERSES_V2) || descriptor.reserved[0] || descriptor.reserved[1] ||
            !descriptor.prepare || !descriptor.receive || !descriptor.retire ||
            !descriptor.scratch_begin || !descriptor.scratch_end)
            return false;
        std::string name(descriptor.name_utf8, descriptor.name_bytes);
        if (!valid_text(name) || !names.insert(std::move(name)).second)
            return false;
        for (uint64_t j = 0; j < descriptor.init_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.init_shapes[j]))
                return false;
        for (uint64_t j = 0; j < descriptor.protocol_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.protocols[j].payload) ||
                !ores::source_transfer::valid_layout(descriptor.protocols[j].reply))
                return false;
        out.push_back(descriptor);
    }
    return true;
}
[[maybe_unused]] bool read_descriptors(uint64_t count, decltype(&oreslang_source_actor_descriptor_v1) describe,
                                       std::vector<OresSourceGenericActorDescriptorV1> &out) {
    if (count > max_local_actors)
        return false;
    std::set<std::string> names;
    for (uint64_t i = 0; i < count; ++i) {
        OresSourceGenericActorDescriptorV1 descriptor{};
        if (!describe(i, sizeof descriptor, &descriptor) ||
            descriptor.abi_version != ORES_SOURCE_ACTOR_ABI_V1 || descriptor.struct_size != sizeof descriptor ||
            !descriptor.name_utf8 || !descriptor.name_bytes || descriptor.name_bytes > 1024 ||
            !valid_shape(descriptor.payload) || !valid_shape(descriptor.reply) ||
            descriptor.unary > 1 || descriptor.serial > 1 || !descriptor.receive ||
            descriptor.init_arity || descriptor.init || descriptor.resume || descriptor.retire)
            return false;
        std::string name(descriptor.name_utf8, descriptor.name_bytes);
        if (!valid_text(name) || !names.insert(std::move(name)).second)
            return false;
        out.push_back(descriptor);
    }
    return true;
}
bool load_descriptors([[maybe_unused]] OresSourceRootContextV1 &context) {
#if defined(ORES_SOURCE_HAS_GENERIC_ACTORS_V2) && ORES_SOURCE_HAS_GENERIC_ACTORS_V2
    return read_descriptors(oreslang_source_actor_count_v2(), oreslang_source_actor_descriptor_v2, context.descriptors_v2);
#elif defined(ORES_SOURCE_HAS_GENERIC_ACTORS) && ORES_SOURCE_HAS_GENERIC_ACTORS
    return read_descriptors(oreslang_source_actor_count_v1(), oreslang_source_actor_descriptor_v1, context.descriptors);
#else
    return true;
#endif
}
bool load_pipe_descriptors(OresSourceRootContextV1 &context) {
#if !defined(ORES_SOURCE_HAS_PIPE_ACTORS) || !ORES_SOURCE_HAS_PIPE_ACTORS
    (void)context;
    return true;
#else
    const auto count = oreslang_source_pipe_actor_count_v1();
    if (count > max_local_actors)
        return false;
    std::set<std::string> names;
    for (uint64_t i = 0; i < count; ++i) {
        OresSourcePipeActorDescriptorV1 descriptor{};
        if (!oreslang_source_pipe_actor_descriptor_v1(i, sizeof descriptor, &descriptor) ||
            descriptor.abi_version != ORES_SOURCE_PIPE_ACTOR_ABI_V1 || descriptor.struct_size != sizeof descriptor ||
            !descriptor.name_utf8 || !descriptor.name_bytes || descriptor.name_bytes > 1024 ||
            descriptor.init_count > 16 || (descriptor.init_actor_mask >> descriptor.init_count) ||
            (descriptor.init_count && (!descriptor.init || !descriptor.init_shapes)) || !descriptor.prepare ||
            !descriptor.receive || !descriptor.resume || !descriptor.cancel || !descriptor.retire ||
            !descriptor.scratch_begin || !descriptor.scratch_end ||
            !ores::source_transfer::valid_layout(descriptor.input) || !ores::source_transfer::valid_layout(descriptor.output))
            return false;
        std::string name(descriptor.name_utf8, descriptor.name_bytes);
        if (!valid_text(name) || !names.insert(std::move(name)).second)
            return false;
        for (uint64_t j = 0; j < descriptor.init_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.init_shapes[j]))
                return false;
        context.pipe_descriptors.push_back(descriptor);
    }
    return true;
#endif
}
void mail_force_locked(OresSourceRootContextV1 &context, LocalActor &actor);
void mail_publish(OresSourceRootContextV1 &context, LocalActor &sender);
void mail_discard(OresSourceRootContextV1 &context, LocalActor &sender);
void mail_stop_locked(OresSourceRootContextV1 &context, LocalActor &actor);
void mail_stop_conversations_locked(OresSourceRootContextV1 &context, int64_t owner);
void mail_wait_locked(LocalActor &actor, OresNativeWakeTicket ticket);
bool mail_drained_locked(OresSourceRootContextV1 &context);
#include "AttoSourceActorPoolsV1.inc"
void publish_waiter(OresSourceRootContextV1 &context, OresNativeWakeTicket &ticket,
                    OresNativeWakeOutcome outcome = ORES_NATIVE_WAKE_READY) {
    if (!ticket.slot_generation)
        return;
    const auto issued = ticket;
    ticket = {};
    const auto status = publish_wake(context, issued, outcome);
    require(status == ORES_NATIVE_WAKE_PUBLISHED || status == ORES_NATIVE_WAKE_PRODUCER_RETIRED ||
            status == ORES_NATIVE_WAKE_TARGET_RETIRED || context.cancellation.load(std::memory_order_acquire));
}
void MailAnswer::drop() noexcept {
    if (auto *const context = std::exchange(context_, nullptr)) {
        std::lock_guard<std::mutex> guard(context->answers_mutex);
        context->lost_answers.emplace_back(request_, why);
    }
}
void fail_request(OresSourceRootContextV1 &context, Request &request, int64_t phase, Failure error) {
    request.timed_out = request.timed_out || request.overdue();
    request.reply.reset();
    request.reply_v2.reset();
    request.payload_v2.reset();
    request.error = std::move(error);
    request.error_phase = phase;
    request.completed = true;
    request.payload = {};
    publish_waiter(context, request.waiter);
}
void serve_started_locked(OresSourceRootContextV1 &context);
void end_watches_locked(OresSourceRootContextV1 &context);
void notify_local_waits(OresSourceRootContextV1 &context, const Pending *exclude = nullptr) {
    serve_started_locked(context);
    end_watches_locked(context);
    const auto notify = [&](const Pending &pending, OresNativeWakeTicket ticket) {
        if (&pending == exclude || pending.completed || !ticket.slot_generation)
            return;
        if (pending.kind == PendingKind::channel_read || pending.kind == PendingKind::channel_write ||
            pending.kind == PendingKind::mixed_select)
            // NIO or cancellation may already have won the same ticket. The
            // scheduler atomically retires the losing watch/timer publication.
            (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_READY);
    };
    notify(context.pending, context.ticket);
    for (const auto &[id, task] : context.tasks) {
        (void)id;
        notify(task->pending, task->ticket);
    }
}
bool pending_channel_reference(const Pending &pending, int64_t channel) {
    if ((pending.kind == PendingKind::channel_read || pending.kind == PendingKind::channel_write) &&
        pending.future == channel)
        return true;
    if (pending.kind != PendingKind::mixed_select)
        return false;
    return std::any_of(pending.mixed_arms.begin(), pending.mixed_arms.end(), [channel](const auto &arm) {
        return arm.kind == ORES_SOURCE_SELECT_CHANNEL && arm.capability == channel;
    });
}
void reap_retired_channels_locked(OresSourceRootContextV1 &context) {
    if (!std::exchange(context.retired_channels, false))
        return;
    for (auto it = context.channels.begin(); it != context.channels.end();) {
        const auto id = it->first;
        if (!it->second.owner_retired) {
            ++it;
            continue;
        }
        if (pending_channel_reference(context.pending, id)) {
            context.retired_channels = true;
            ++it;
            continue;
        }
        const auto pending = std::any_of(context.tasks.begin(), context.tasks.end(), [id](const auto &entry) {
            return pending_channel_reference(entry.second->pending, id);
        });
        if (pending) {
            context.retired_channels = true;
            ++it;
            continue;
        }
        for (auto &[task_id, task] : context.tasks) {
            (void)task_id;
            task->channel_authority.erase(id);
        }
        it = context.channels.erase(it);
    }
}
void retire_channel_locked(OresSourceRootContextV1 &context, LocalChannel &channel) {
    channel.closed = true;
    channel.owner_retired = context.retired_channels = true;
    channel.values.clear();
}
// A channel whose owner has ended lives as long as a task that runs may use it, or
// a value that somebody may still read has it inside.
void free_orphan_channels_locked(OresSourceRootContextV1 &context) {
    if (context.orphan_channels.empty())
        return;
    std::set<int64_t> lost = context.orphan_channels;
    std::vector<int64_t> found;
    const auto reach = [&](int64_t id) {
        if (lost.erase(id))
            found.push_back(id);
    };
    const auto look = [&](const auto &self, const ores::source_transfer::FrozenValue &value) -> void {
        if (value.channel)
            reach(value.scalar);
        for (const auto &child : value.children)
            self(self, child);
    };
    const auto look_at = [&](const std::optional<ores::source_transfer::FrozenValue> &value) {
        if (value)
            look(look, *value);
    };
    look_at(context.pending.value);
    for (const auto &[id, task] : context.tasks) {
        (void)id;
        look_at(task->pending.value);
        look_at(task->result_v2);
        if (!task->completed)
            for (const auto channel : task->channel_authority)
                reach(channel);
    }
    for (const auto &[id, channel] : context.channels) {
        if (channel.main_holds)
            reach(id);
        if (!context.orphan_channels.count(id))
            for (const auto &value : channel.values)
                look(look, value);
    }
    while (!found.empty()) {
        const auto &channel = context.channels.at(found.back());
        found.pop_back();
        for (const auto &value : channel.values)
            look(look, value);
    }
    for (const auto id : lost) {
        context.orphan_channels.erase(id);
        retire_channel_locked(context, context.channels.at(id));
    }
}
void retire_scope_channels_locked(OresSourceRootContextV1 &context, int64_t owner) {
    for (auto &[id, channel] : context.channels) {
        if (channel.owner_task != owner)
            continue;
        if (channel.shared) {
            channel.owner_task = -1;
            context.orphan_channels.insert(id);
        } else
            retire_channel_locked(context, channel);
    }
    free_orphan_channels_locked(context);
    notify_local_waits(context);
    reap_retired_channels_locked(context);
}
// The same words as the other backends. The code stays for programs that read it.
Failure channel_closed_failure() { return {EPIPE, "channel is closed"}; }
// A channel without room hands a value only to somebody who waits for it. That
// reader takes the value in its own turn, so until then it lies in the channel,
// and the next write needs another reader. A `select` takes one value, so it does
// not count while another of its channels has one for it.
size_t waiting_readers(const OresSourceRootContextV1 &context, int64_t id, const LocalChannel &channel) {
    const auto waits = [&](const Pending &pending) {
        if (pending.completed || pending.kind == PendingKind::channel_write || !pending_channel_reference(pending, id))
            return false;
        return pending.kind != PendingKind::mixed_select ||
            std::none_of(pending.mixed_arms.begin(), pending.mixed_arms.end(), [&](const auto &arm) {
                return arm.kind == ORES_SOURCE_SELECT_CHANNEL && arm.capability != id &&
                    !context.channels.at(arm.capability).values.empty();
            });
    };
    size_t count = waits(context.pending) + channel.started_reads.size();
    for (const auto &[task_id, task] : context.tasks) {
        (void)task_id;
        count += !task->operation && !task->cancelled && waits(task->pending);
    }
    return count;
}
bool has_room(const OresSourceRootContextV1 &context, int64_t id, const LocalChannel &channel) {
    return channel.values.size() < (channel.capacity ? channel.capacity : waiting_readers(context, id, channel));
}
// Takes a value or hands one over, if that is possible now.
bool move_through_channel(const OresSourceRootContextV1 &context, LocalChannel &channel, Pending &pending) {
    if (pending.kind == PendingKind::channel_write) {
        if (channel.closed) {
            pending.value.reset();
            pending.write_error = channel_closed_failure();
        } else {
            if (!has_room(context, pending.future, channel))
                return false;
            require(pending.value.has_value());
            ATTO_SCHEDULE_RECORD("Q %lld w %lld", (long long)pending.owner_task, (long long)pending.future);
            channel.values.push_back(std::move(*pending.value));
            pending.value.reset();
        }
    } else {
        if (channel.values.empty()) {
            if (!channel.closed)
                return false;
            pending.write_error = channel_closed_failure();
        } else {
            ATTO_SCHEDULE_RECORD("Q %lld r %lld", (long long)pending.owner_task, (long long)pending.future);
            pending.value = std::move(channel.values.front());
            channel.values.pop_front();
        }
    }
    return true;
}
#include "AttoSourceStartedChannelsV1.inc"
bool complete_channel(OresSourceRootContextV1 &context, Pending &pending) {
    auto &channel = context.channels.at(pending.future);
    if (started_before(context, channel, pending.kind, pending.order) || !move_through_channel(context, channel, pending))
        return false;
    pending.completed = true;
    notify_local_waits(context, &pending);
    return true;
}
bool complete_mixed(OresSourceRootContextV1 &context, Pending &pending) {
    for (size_t offset = 0; offset < pending.mixed_arms.size(); ++offset) {
        const auto ordinal = (pending.inline_cursor + offset) % pending.mixed_arms.size();
        const auto arm = pending.mixed_arms[ordinal];
        if (arm.kind == ORES_SOURCE_SELECT_STREAM) {
            auto line = poll_line(context.streams.at(arm.capability));
            if (!line)
                continue;
            pending.line = std::move(line);
        } else if (arm.kind == ORES_SOURCE_SELECT_CHANNEL) {
            auto &channel = context.channels.at(arm.capability);
            if (channel.values.empty()) {
                if (!channel.closed)
                    continue;
                pending.write_error = channel_closed_failure();
            } else if (started_before(context, channel, PendingKind::channel_read, pending.order)) {
                continue;
            } else {
                pending.value = std::move(channel.values.front());
                channel.values.pop_front();
            }
        } else {
            if (!context.tasks.at(arm.capability)->completed)
                continue;
        }
        pending.future = arm.capability;
        pending.mixed_ordinal = ordinal;
        pending.completed = true;
        notify_local_waits(context, &pending);
        return true;
    }
    return false;
}
#if defined(ATTO_APP_HOST) && ATTO_APP_HOST
constexpr bool has_app_host = true;
#else
constexpr bool has_app_host = false;
#endif
// The signal that asks this program to end, or 0. Inside an app, signals belong
// to the app, and it asks instead.
int stop_request(OresSourceRootContextV1 &context, const sigset_t &signals) {
    if (has_app_host)
        return context.host_stop.exchange(0, std::memory_order_acq_rel);
    sigset_t pending;
    require(sigpending(&pending) == 0);
    if (!sigismember(&pending, SIGINT) && !sigismember(&pending, SIGTERM))
        return 0;
    int signal;
    require(sigwait(&signals, &signal) == 0);
    return signal;
}
#include "AttoSourceThreadsV1.inc"
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
#include "AttoSourceFilesV1.inc"
#else
void detach_file_waiter_locked(OresSourceRootContextV1 &, const Pending &) {}
void release_file_waiter_locked(OresSourceRootContextV1 &, const Pending &) {}
#endif
bool scope_finished(const OresSourceRootContextV1 &context, const TaskScope &scope) {
    for (const auto id : scope.children) {
        const auto found = context.tasks.find(id);
        if (found != context.tasks.end() && !found->second->completed && !found->second->operation)
            return false;
    }
    return true;
}
bool children_finished(const OresSourceRootContextV1 &context, int64_t parent) {
    for (const auto &[id, task] : context.tasks) {
        (void)id;
        if (task->owner_task == parent && !task->completed && !task->operation)
            return false;
    }
    return true;
}
void cancel_task_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task);
// A failure of a child that nobody awaited. Cancelling a child is not one.
bool unheard(const OresSourceTaskContextV1 &task) {
    return task.completed && task.error && !task.cancelled && !task.operation && !task.heard;
}
// A cleanup that still runs waits for this task.
bool serves_cleanup(const OresSourceRootContextV1 &context, const OresSourceTaskContextV1 &task) {
    if (task.cancelled || !cleanup_work(context, task))
        return false;
    const auto owner = context.tasks.find(task.owner_task);
    return owner != context.tasks.end() && !owner->second->completed &&
        (cleaning(context, *owner->second) || serves_cleanup(context, *owner->second));
}
void give_back_locked(OresSourceRootContextV1 &context, int64_t parent);
void cancel_children_locked(OresSourceRootContextV1 &context, int64_t parent) {
    give_back_locked(context, parent);
    for (auto &[id, child] : context.tasks) {
        (void)id;
        if (child->owner_task == parent)
            cancel_task_locked(context, *child);
    }
}
void cancel_task_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task) {
    if (task.operation)
        return; // it belongs to its channel
    if (task.completed || (task.deferred_completion && !task.deferred_success))
        return; // a failure that came first stays one
    task.cancelled = true;
    if (task.unwinding.active && task.unwinding.scope)
        return; // a failed scope stopped it: that cleanup runs to its end first
    if (cleaning(context, task))
        return; // the tasks it has now belong to its cleanup
    cancel_children_locked(context, task.id);
    if (task.pending.kind == PendingKind::actor_request) {
        const auto request = context.requests.find(task.pending.future);
        if (request != context.requests.end())
            request->second->waiter = {};
    } else if (task.pending.kind == PendingKind::pipe_graph) {
        context.pipe_graphs.at(task.pending.future).waiter = {};
    } else if (task.pending.kind == PendingKind::task_children) {
        task.children_waiter = {};
    } else if (task.pending.kind == PendingKind::task_scope) {
        const auto scope = context.scopes.find(task.pending.future);
        if (scope != context.scopes.end())
            scope->second.waiter = {};
    } else if (task.pending.kind == PendingKind::task_join) {
        const auto child = context.tasks.find(task.pending.future);
        if (child != context.tasks.end())
            child->second->waiter = {};
    }
    release_thread_waiter_locked(context, task.pending);
    release_file_waiter_locked(context, task.pending);
    if (task.ticket.slot_generation)
        (void)publish_wake(context, task.ticket, ORES_NATIVE_WAKE_CANCELLED);
}
bool complete_pending(OresSourceRootContextV1 &context, Pending &pending);
#include "AttoSourceTaskScopesV1.inc"
void abandon_task_pending_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task) {
    if (task.pending.kind == PendingKind::actor_request) {
        const auto request = context.requests.find(task.pending.future);
        if (request != context.requests.end()) {
            request->second->waiter = {};
            if (request->second->completed)
                context.requests.erase(request);
            else
                request->second->abandoned = true;
        }
    } else if (task.pending.kind == PendingKind::pipe_graph) {
        context.pipe_graphs.at(task.pending.future).waiter = {};
    } else if (task.pending.kind == PendingKind::task_children) {
        task.children_waiter = {};
    } else if (task.pending.kind == PendingKind::task_scope) {
        const auto scope = context.scopes.find(task.pending.future);
        if (scope != context.scopes.end())
            scope->second.waiter = {};
    } else if (task.pending.kind == PendingKind::task_join) {
        const auto child = context.tasks.find(task.pending.future);
        if (child != context.tasks.end())
            child->second->waiter = {};
    } else if (task.pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(task.pending.fd);
        if (owner != context.output_owners.end() && owner->second == task.id)
            context.output_owners.erase(owner);
    }
    release_thread_waiter_locked(context, task.pending);
    release_file_waiter_locked(context, task.pending);
    task.pending = {};
    serve_line_without_locked(context);
}
// Nobody can await an abandoned request, so its receipt goes with its reply.
void reap_abandoned_requests_locked(OresSourceRootContextV1 &context) {
    for (auto i = context.requests.begin(); i != context.requests.end();)
        i = i->second->abandoned && i->second->completed ? context.requests.erase(i) : std::next(i);
}
// A cancelled or failed task may end before it awaits a request it admitted.
void abandon_task_requests_locked(OresSourceRootContextV1 &context, int64_t task_id) {
    for (auto &[id, request] : context.requests) {
        (void)id;
        if (request->caller_task == task_id) {
            request->waiter = {};
            request->abandoned = true;
        }
    }
    reap_abandoned_requests_locked(context);
}
void notify_pipe_graph_locked(OresSourceRootContextV1 &context, int64_t graph_id) {
    if (!graph_id)
        return;
    auto &graph = context.pipe_graphs.at(graph_id);
    if (graph.waiter.slot_generation) {
        const auto ticket = graph.waiter;
        graph.waiter = {};
        (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_READY);
    }
}
void cancel_pipe_invocation_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    actor.pipe_cancelled = true;
    if (actor.pipe_pending.kind == PendingKind::actor_request) {
        const auto request = context.requests.find(actor.pipe_pending.future);
        if (request != context.requests.end())
            request->second->waiter = {};
    }
    release_thread_waiter_locked(context, actor.pipe_pending);
    detach_file_waiter_locked(context, actor.pipe_pending);
    if (actor.pipe_ticket.slot_generation)
        (void)publish_wake(context, actor.pipe_ticket, ORES_NATIVE_WAKE_CANCELLED);
}
void fail_pipe_graph_locked(OresSourceRootContextV1 &context, PipeGraph &graph, Failure error) {
    if (!graph.error)
        graph.error = std::move(error);
    for (auto &edge : graph.edges)
        edge.queue.clear();
    if (!graph.output_offset) {
        graph.output.clear();
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto writer = context.output_owners.find(context.stdio[1]);
        if (writer != context.output_owners.end() && writer->second == graph.owner_task)
            context.output_owners.erase(writer);
    }
    for (const auto stage : graph.stages) {
        auto &actor = context.actors.at(stage);
        if (actor.pipe_busy)
            cancel_pipe_invocation_locked(context, actor);
    }
    notify_pipe_graph_locked(context, graph.id);
}
bool pipe_busy(const OresSourceRootContextV1 &context, const PipeGraph &graph) {
    for (const auto stage : graph.stages)
        if (context.actors.at(stage).pipe_busy)
            return true;
    return false;
}
void wake_pipe_producer_locked(OresSourceRootContextV1 &context, PipeGraph &graph, size_t edge) {
    if (!edge)
        return;
    auto &actor = context.actors.at(graph.stages.at(edge - 1));
    if (actor.pipe_pending.kind == PendingKind::pipe_emit && actor.pipe_ticket.slot_generation)
        (void)publish_wake(context, actor.pipe_ticket, ORES_NATIVE_WAKE_READY);
}
bool admit_pipe_stage_locked(OresSourceRootContextV1 &context, PipeGraph &graph, size_t stage) {
    auto &actor = context.actors.at(graph.stages[stage]);
    auto &input = graph.edges[stage];
    if (actor.pipe_busy || actor.stop_requested || actor.stopped || input.queue.empty())
        return false;
    auto request = std::make_unique<Request>();
    request->id = context.new_handle();
    request->actor = actor.id;
    request->pipe = true;
    request->payload_v2 = std::move(input.queue.front());
    const auto id = request->id;
    auto *bound = request.get();
    context.requests.emplace(id, std::move(request));
    if (ores_native_actor_scheduler_try_send_receipted(context.scheduler, actor.ref, static_cast<uint64_t>(id),
                                                       &bound->sequence) != ORES_NATIVE_SEND_ACCEPTED) {
        context.requests.erase(id);
        fail_pipe_graph_locked(context, graph, io_failure(EIO, "pipeline stage admission failed"));
        return false;
    }
    actor.pipe_busy = true;
    actor.pipe_mail = id;
    actor.pipe_cancelled = false;
    input.queue.pop_front();
    wake_pipe_producer_locked(context, graph, stage);
    return true;
}
bool drain_pipe_output_locked(OresSourceRootContextV1 &context, PipeGraph &graph) {
    auto &edge = graph.edges.back();
    bool progress = false;
    if (graph.output.empty() && !edge.queue.empty()) {
        graph.output = std::move(edge.queue.front().text);
        if (graph.output.size() > max_output_record + 1) {
            fail_pipe_graph_locked(context, graph, io_failure(EOVERFLOW, "pipeline output record exceeds bound"));
            return false;
        }
        graph.output_offset = 0;
        edge.queue.pop_front();
        wake_pipe_producer_locked(context, graph, graph.edges.size() - 1);
        progress = true;
    }
    if (graph.output.empty()) {
        graph.stdout_wait = false;
        return progress;
    }
    const auto descriptor = context.stdio[1];
    std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
    const auto owner = context.output_owners.find(descriptor);
    if (owner != context.output_owners.end() && owner->second != graph.owner_task) {
        graph.stdout_wait = true;
        return progress;
    }
    context.output_owners.emplace(descriptor, graph.owner_task);
    for (unsigned attempt = 0; attempt < 16 && graph.output_offset < graph.output.size(); ++attempt) {
        const auto count = ::write(descriptor, graph.output.data() + graph.output_offset,
                                   graph.output.size() - graph.output_offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            graph.stdout_wait = true;
            return progress;
        }
        if (count <= 0) {
            context.output_owners.erase(descriptor);
            graph.output.clear();
            graph.output_offset = 0;
            fail_pipe_graph_locked(context, graph, io_failure(count < 0 ? errno : EIO, "pipeline output failed"));
            return progress;
        }
        progress = true;
        graph.output_offset += static_cast<size_t>(count);
    }
    if (graph.output_offset == graph.output.size()) {
        context.output_owners.erase(descriptor);
        graph.output.clear();
        graph.output_offset = 0;
        graph.stdout_wait = false;
    } else
        graph.stdout_wait = true;
    return progress;
}
bool complete_pipe_graph_locked(OresSourceRootContextV1 &context, Pending &pending) {
    auto &graph = context.pipe_graphs.at(pending.future);
    graph.waiter = {};
    graph.stdin_wait = false;
    graph.stdout_wait = false;
    if (!graph.error) {
        for (const auto stage : graph.stages) {
            const auto &actor = context.actors.at(stage);
            if (actor.init_error || actor.stopped || actor.stop_requested) {
                fail_pipe_graph_locked(context, graph, io_failure(EIO, "pipeline stage did not become ready"));
                break;
            }
            if (!actor.init_completed)
                return false;
        }
    }
    if (!graph.error) {
        for (unsigned pass = 0; pass < 64; ++pass) {
            bool progress = drain_pipe_output_locked(context, graph);
            if (graph.error)
                break;
            auto &first = graph.edges.front();
            while (!graph.input_eof && first.queue.size() < first.capacity) {
                auto line = poll_line(context.streams.at(graph.stream));
                if (!line) {
                    graph.stdin_wait = true;
                    break;
                }
                progress = true;
                graph.stdin_wait = false;
                if (line->kind == ORES_SOURCE_LINE_ERROR) {
                    fail_pipe_graph_locked(context, graph, line->error);
                    break;
                }
                if (line->kind == ORES_SOURCE_LINE_EOF) {
                    graph.input_eof = true;
                    graph.stdin_wait = false;
                    break;
                }
                ores::source_transfer::FrozenValue value;
                value.text = std::move(line->text);
                first.queue.push_back(std::move(value));
            }
            if (graph.error)
                break;
            for (size_t stage = graph.stages.size(); stage-- > 0;) {
                if (admit_pipe_stage_locked(context, graph, stage))
                    progress = true;
                if (graph.error)
                    break;
            }
            if (!progress || graph.error)
                break;
        }
    }
    if (graph.error) {
        if (!graph.output.empty())
            (void)drain_pipe_output_locked(context, graph);
        graph.completed = graph.output.empty() && !pipe_busy(context, graph);
    }
    else if (graph.input_eof && graph.output.empty() && !pipe_busy(context, graph))
        graph.completed = std::all_of(graph.edges.begin(), graph.edges.end(), [](const PipeEdge &edge) { return edge.queue.empty(); });
    pending.completed = graph.completed;
    return pending.completed;
}
bool complete_pipe_emit_locked(OresSourceRootContextV1 &context, Pending &pending) {
    auto &graph = context.pipe_graphs.at(pending.future);
    if (graph.error) {
        pending.completed = true;
        return true;
    }
    auto &edge = graph.edges.at(static_cast<size_t>(pending.stream));
    if (edge.queue.size() >= edge.capacity)
        return false;
    require(pending.value.has_value());
    edge.queue.push_back(std::move(*pending.value));
    pending.value.reset();
    pending.completed = true;
    notify_pipe_graph_locked(context, graph.id);
    return true;
}
bool pipe_children_done(const OresSourceRootContextV1 &context, int64_t owner) {
    for (const auto &[id, actor] : context.actors) {
        (void)id;
        if (actor.descriptor_pipe && actor.owner_task == owner &&
            !actor_finished(context, actor))
            return false;
    }
    return true;
}
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
bool complete_local_pending_step_locked(OresSourceRootContextV1 &context, Pending &pending);
bool complete_local_pending_locked(OresSourceRootContextV1 &context, Pending &pending) {
    if (pending.completed)
        return true;
    if (!complete_local_pending_step_locked(context, pending))
        return false;
    ATTO_SCHEDULE_RECORD("H %lld %d %lld", (long long)pending.owner_task, static_cast<int>(pending.kind),
                         (long long)pending.future);
    return true;
}
bool complete_local_pending_step_locked(OresSourceRootContextV1 &context, Pending &pending) {
#else
bool complete_local_pending_locked(OresSourceRootContextV1 &context, Pending &pending) {
    if (pending.completed)
        return true;
#endif
    switch (pending.kind) {
    case PendingKind::pipe_graph:
        return complete_pipe_graph_locked(context, pending);
    case PendingKind::pipe_emit:
        return complete_pipe_emit_locked(context, pending);
    case PendingKind::pipe_retire:
        pending.completed = pipe_children_done(context, pending.future);
        break;
    case PendingKind::task_scope:
        pending.completed = scope_finished(context, context.scopes.at(pending.future));
        break;
    case PendingKind::task_children:
        pending.completed = children_finished(context, pending.future);
        break;
    case PendingKind::channel_read:
    case PendingKind::channel_write:
        return complete_channel(context, pending);
    case PendingKind::mixed_select:
        return complete_mixed(context, pending);
    case PendingKind::actor_spawn:
        pending.completed = context.actors.at(pending.future).init_completed;
        break;
    case PendingKind::actor_request: {
        auto &request = *context.requests.at(pending.future);
        if (!request.completed) {
            const auto &actor = context.actors.at(request.actor);
            if (actor.stopped && actor_finished(context, actor))
                fail_request(context, request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(ECANCELED, "actor stopped"));
        }
        // Do not free a request still owned by queued DATA or an active turn.
        if (!request.completed && request.overdue())
            request.timed_out = true;
        pending.completed = request.completed || request.timed_out;
        break;
    }
    case PendingKind::mail_drain:
        pending.completed = mail_drained_locked(context);
        break;
    case PendingKind::actor_done:
        if (context.actors.at(pending.future).mail) {
            pending.completed = context.actors.at(pending.future).stopped;
            break;
        }
        pending.completed = actor_finished(context, context.actors.at(pending.future));
        break;
    case PendingKind::task_join:
        pending.completed = context.tasks.at(pending.future)->completed;
        break;
    case PendingKind::thread_join:
        pending.completed = context.threads.at(pending.future)->state >= ThreadState::finished;
        break;
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    case PendingKind::file: {
        const auto work = context.files.works.find(pending.future);
        pending.completed = work == context.files.works.end() || work->second->done;
        break;
    }
#endif
    default:
        break;
    }
    return pending.completed;
}
// What a wait in a schedule trace is for: an id, or a deadline.
[[maybe_unused]] long long schedule_object(const Pending &pending) {
    return static_cast<long long>(pending.kind == PendingKind::sleep ? static_cast<int64_t>(pending.deadline) : pending.future);
}
bool local_pending(PendingKind kind) {
    return kind == PendingKind::actor_spawn || kind == PendingKind::actor_request || kind == PendingKind::actor_done ||
           kind == PendingKind::task_join || kind == PendingKind::channel_read || kind == PendingKind::channel_write ||
           kind == PendingKind::mixed_select || kind == PendingKind::task_scope || kind == PendingKind::task_children ||
           kind == PendingKind::pipe_graph || kind == PendingKind::pipe_emit || kind == PendingKind::pipe_retire ||
           kind == PendingKind::mail_drain || kind == PendingKind::thread_join || kind == PendingKind::file;
}
void arm_local_pending_locked(OresSourceRootContextV1 &context, Pending &pending, OresNativeWakeTicket ticket) {
    if (complete_local_pending_locked(context, pending)) {
        publish_waiter(context, ticket);
        return;
    }
    if (pending.kind == PendingKind::pipe_graph) {
        auto &graph = context.pipe_graphs.at(pending.future);
        graph.waiter = ticket;
        if (graph.stdout_wait)
            require(ores_native_actor_scheduler_arm_wake_io(context.scheduler, ticket, context.stdio[1], ORES_NATIVE_IO_WRITABLE));
        else if (graph.stdin_wait)
            require(ores_native_actor_scheduler_arm_wake_io(context.scheduler, ticket, context.stdio[0], ORES_NATIVE_IO_READABLE));
        return;
    }
    if (pending.kind == PendingKind::pipe_emit)
        return;
    if (pending.kind == PendingKind::task_scope) {
        auto &scope = context.scopes.at(pending.future);
        require(!scope.waiter.slot_generation);
        scope.waiter = ticket;
        return;
    }
    if (pending.kind == PendingKind::task_children) {
        auto &task = *context.tasks.at(pending.future);
        require(!task.children_waiter.slot_generation);
        task.children_waiter = ticket;
        return;
    }
    if (pending.kind == PendingKind::channel_read || pending.kind == PendingKind::channel_write)
        return; // A channel admission/consumption publishes the exact pending ticket.
    if (pending.kind == PendingKind::mixed_select) {
        bool stdin_watch = false, tail_watch = false;
        for (const auto &arm : pending.mixed_arms) {
            if (arm.kind != ORES_SOURCE_SELECT_STREAM)
                continue;
            if (context.streams.at(arm.capability).stdin_stream)
                stdin_watch = true;
            else
                tail_watch = true;
        }
        if (stdin_watch && tail_watch)
            require(ores_native_actor_scheduler_arm_wake_io_timeout(context.scheduler, ticket, context.stdio[0],
                                                                     ORES_NATIVE_IO_READABLE, tail_check_ns));
        else if (stdin_watch)
            require(ores_native_actor_scheduler_arm_wake_io(context.scheduler, ticket, context.stdio[0], ORES_NATIVE_IO_READABLE));
        else if (tail_watch)
            require(ores_native_actor_scheduler_arm_wake_timer(context.scheduler, ticket, tail_check_ns));
        return;
    }
    if (pending.kind == PendingKind::mail_drain) {
        require(!context.drain_waiter.slot_generation);
        context.drain_waiter = ticket;
        return;
    }
    if ((pending.kind == PendingKind::actor_spawn || pending.kind == PendingKind::actor_done) &&
        context.actors.at(pending.future).mail) {
        mail_wait_locked(context.actors.at(pending.future), ticket);
        return;
    }
    if (pending.kind == PendingKind::actor_spawn) {
        auto &actor = context.actors.at(pending.future);
        require(!actor.init_waiter.slot_generation);
        actor.init_waiter = ticket;
        return;
    }
    if (pending.kind == PendingKind::actor_request) {
        auto &request = *context.requests.at(pending.future);
        const auto &actor = context.actors.at(request.actor);
        if (request.deadline) {
            // One producer per wake ticket. Use the scheduler's bounded check
            // for timed waits so a late handler never publishes a stale wake.
            const auto now = now_ns();
            const uint64_t delay = now < request.deadline ? request.deadline - now : 1;
            require(ores_native_actor_scheduler_arm_wake_timer(own_scheduler(context, ticket.target), ticket,
                                                                std::min(delay, tail_check_ns)));
            return;
        }
        if (!actor.stopped) {
            require(!request.waiter.slot_generation);
            request.waiter = ticket;
            return;
        }
    } else if (pending.kind == PendingKind::task_join) {
        auto &task = *context.tasks.at(pending.future);
        require(!task.waiter.slot_generation);
        task.waiter = ticket;
        return;
    } else if (pending.kind == PendingKind::thread_join) {
        auto &thread = *context.threads.at(pending.future);
        require(!thread.waiter.slot_generation);
        thread.waiter = ticket;
        return;
    }
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    if (pending.kind == PendingKind::file) {
        auto &work = *context.files.works.at(pending.future);
        require(!work.waiter.slot_generation);
        work.waiter = ticket;
        return;
    }
#endif
    // DONE has no external arrival callback; observe actual terminal accounting
    // through a bounded scheduler timer instead of spinning on a carrier.
    require(ores_native_actor_scheduler_arm_wake_timer(own_scheduler(context, ticket.target), ticket, tail_check_ns));
}
LocalActor *actor_for_slot_locked(OresSourceRootContextV1 &context, size_t slot) {
    if (slot < context.request_slots.size() && context.request_slots[slot])
        return context.request_slots[slot];
    for (auto &[id, actor] : context.actors) {
        (void)id;
        if (actor.ref.actor_slot == slot)
            return &actor;
    }
    return nullptr;
}
void actor_attach(LocalActor &actor, bool first) {
    if (first) {
        require(ores_string_region_begin(0) == 0);
        require(ores_record_region_root_create(&actor.records));
    } else
        require(ores_string_region_attach(&actor.strings));
    require(ores_record_region_root_attach(actor.records));
}
void actor_detach(LocalActor &actor) {
    require(ores_record_region_root_detach(actor.records));
    actor.strings = ores_string_region_detach(string_bytes, string_handles);
    require(actor.strings != nullptr);
}
bool actor_drop(OresSourceGenericActorContextV1 &invocation) {
    auto &actor = *invocation.actor;
    bool success = true;
    if (actor.prepared) {
        const auto retire = actor.descriptor_pipe ? actor.descriptor_pipe->retire : actor.descriptor_v2->retire;
        success = retire(&invocation, actor.initialized ? 1 : 0) == ORES_SOURCE_ROOT_COMPLETED;
    }
    actor.bytes.clear();
#if ATTO_SOURCE_SQLITE
    actor.statements.clear();
    actor.connections.clear();
#endif
    require(ores_record_region_root_detach(actor.records));
    require(ores_record_region_root_drop(actor.records));
    actor.records = nullptr;
    if (ores_string_region_end())
        success = false;
    std::free(actor.storage);
    actor.storage = nullptr;
    return success;
}
// Validate the authenticated source-root/task supervisor authority and
// count live children until the scheduler's physical DONE receipt. This is
// called with mailbox_mutex held, using the same admission/shutdown fence.
int32_t spawn_parent_locked(OresSourceRootContextV1 &context, bool under_workers, OresNativeActorRef &parent) {
    auto &refusal = active_task && active_task->home ? active_task->operation_failure : context.terminal_failure;
    if (context.retiring || context.cancellation.load(std::memory_order_acquire))
        return ORES_SOURCE_OP_DENIED;
    if (!under_workers) {
        if (context.config.require_explicit_supervisor) {
            refusal = io_failure(EPERM, "E_SUPERVISOR_REQUIRED: select the owning supervisor explicitly");
            return ORES_SOURCE_OP_DENIED;
        }
        parent = context.root;
        return ORES_SOURCE_OP_OK;
    }
    if (!context.workers.scheduler_domain || ores_native_actor_scheduler_poll_done(context.scheduler, context.workers)) {
        refusal = io_failure(EPERM, "E_SUPERVISOR_SELECTION: workers supervisor is unavailable");
        return ORES_SOURCE_OP_DENIED;
    }
    size_t live = 0;
    for (const auto &[id, actor] : context.actors) {
        (void)id;
        if (actor.under_workers && !actor_finished(context, actor))
            ++live;
    }
    if (live >= context.config.workers_max_children) {
        // Resource exhaustion is a checked ordinary failure. A valid
        // owner may trap it; missing authority/cancellation remains denied.
        const auto failure = io_failure(EAGAIN, "E_SPAWN_QUOTA: workers child limit");
        if (active_task) {
            require(active_task->owner == &context);
            active_task->operation_failure = failure;
        } else
            context.terminal_failure = failure;
        return ORES_SOURCE_OP_ERROR;
    }
    parent = context.workers;
    return ORES_SOURCE_OP_OK;
}
bool same_actor_ref(OresNativeActorRef a, OresNativeActorRef b) {
    return a.scheduler_domain && a.scheduler_domain == b.scheduler_domain
        && a.actor_slot == b.actor_slot && a.generation == b.generation;
}
// Called under the source admission mutex before any DATA or guest handle
// is published. Worker-owned children also register their exact parent in
// the VM's finalization/terminal receipt authority.
OresNativeActorRef spawn_registered_actor_locked(OresSourceRootContextV1 &context,
                                                 OresNativeActorRef parent, bool under_workers, bool reuse = false) {
    OresNativeActorRef actor{};
    const size_t slot = reuse ? context.free_slots.back() : context.next_actor_slot;
    const auto take = [&] {
        if (reuse)
            context.free_slots.pop_back();
        else
            ++context.next_actor_slot;
    };
    if (under_workers) {
        actor = ores_native_vm_spawn_supervised(context.vm, ORES_NATIVE_VM_MAIN, slot, parent);
    } else {
        actor = ores_native_actor_scheduler_spawn(context.scheduler, slot);
        if (actor.scheduler_domain
                && !ores_native_actor_scheduler_bind_supervisor(context.scheduler, parent, actor)) {
            // Preserve the legacy unpublished-slot failure path. A burned
            // slot is never reissued without a generation-fenced reclaim.
            take();
            require(ores_native_actor_scheduler_stop_sealed(context.scheduler, actor));
            return {};
        }
    }
    if (actor.scheduler_domain)
        take();
    return actor;
}
void mark_worker_panic_locked(LocalActor &actor, uint64_t correlation) {
    if (!actor.under_workers || actor.terminal_kind == ORES_NATIVE_CONTROL_PANIC)
        return;
    actor.terminal_kind = ORES_NATIVE_CONTROL_PANIC;
    actor.terminal_correlation = correlation;
}
bool stop_actor_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    if (actor.stopped)
        return false;
    if (actor.under_workers && actor.terminal_kind != ORES_NATIVE_CONTROL_PANIC
            && (context.cancellation.load(std::memory_order_acquire) || actor.pipe_cancelled))
        actor.terminal_kind = ORES_NATIVE_CONTROL_CANCELLED;
    if (actor.descriptor_pipe && actor.pipe_busy) {
        actor.stop_requested = true;
        cancel_pipe_invocation_locked(context, actor);
        return true;
    }
    if ((actor.descriptor_v2 || actor.descriptor_pipe) && !actor.retired &&
        !ores_native_actor_scheduler_publish_control(context.scheduler, actor.ref, 0))
        return false;
    if (!ores_native_actor_scheduler_stop_sealed(context.scheduler, actor.ref))
        return false;
    actor.stopped = true;
    // One that a worker scope owns keeps its slot for the receipt of its end.
    if (!actor.descriptor_pipe && !actor.under_workers)
        context.ended_slots.push_back(actor.ref);
    for (auto &[id, request] : context.requests) {
        (void)id;
        if (same_actor_ref(context.actors.at(request->actor).ref, actor.ref) && !request->completed)
            publish_waiter(context, request->waiter);
    }
    return true;
}
// The actors that an ended task or turn leaves running and that nobody else can stop: its
// conversations, and if it failed also its other request actors.
void stop_request_actors_locked(OresSourceRootContextV1 &context, const OresSourceTaskContextV1 &task, bool failed) {
    for (const auto id : task.actor_authority) {
        auto &actor = context.actors.at(id);
        const bool converses = actor.descriptor_v2 && actor.descriptor_v2->serial & ATTO_SOURCE_ACTOR_CONVERSES_V2;
        if (!actor.mail && actor.owner_task == task.id && !actor.stopped && (failed || converses))
            require(stop_actor_locked(context, actor));
    }
    mail_stop_conversations_locked(context, task.id);
}
void actor_init_v2(OresSourceRootContextV1 &context, size_t slot) {
    LocalActor *actor = nullptr;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        actor = actor_for_slot_locked(context, slot);
        require(actor && (actor->descriptor_v2 || actor->descriptor_pipe) && !actor->init_completed);
    }
    require(!active && !active_actor && !active_task &&
            ores_native_actor_scheduler_is_current_actor(context.scheduler, actor->ref));
    ores::source_bytes::Scope byte_scope(actor->bytes);
    actor_attach(*actor, true);
    OresSourceGenericActorContextV1 invocation{&context, actor, nullptr};
    active_actor = &invocation;
    const auto prepare = actor->descriptor_pipe ? actor->descriptor_pipe->prepare : actor->descriptor_v2->prepare;
    const auto init = actor->descriptor_pipe ? actor->descriptor_pipe->init : actor->descriptor_v2->init;
    const auto init_count = actor->descriptor_pipe ? actor->descriptor_pipe->init_count : actor->descriptor_v2->init_count;
    const auto *init_shapes = actor->descriptor_pipe ? actor->descriptor_pipe->init_shapes : actor->descriptor_v2->init_shapes;
    bool success = false;
    try {
        actor->prepared = prepare(&invocation, &actor->access) == ORES_SOURCE_OP_OK;
        if (actor->prepared) {
            std::array<int64_t, 16> arguments{};
            success = true;
            for (uint64_t i = 0; i < init_count; ++i) {
                if (!ores::source_transfer::thaw(init_shapes[i], &actor->access,
                                                actor->init_values[i], arguments[i])) {
                    success = false;
                    break;
                }
            }
            if (success && init)
                success = init(&invocation, arguments.data(), init_count) == ORES_SOURCE_ROOT_COMPLETED;
        }
    } catch (const std::exception &) {
        success = false;
    }
    actor->initialized = success;
    actor->init_values.clear();
    // Even a failed prepare/init may own partial storage. The prepared flag
    // guarantees a compiled retire only runs after its callback is valid.
    if (success)
        actor_detach(*actor);
    else
        (void)actor_drop(invocation);
    active_actor = nullptr;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    actor->init_completed = true;
    if (!success) {
        actor->retired = true;
        actor->init_error = io_failure(EIO, "actor initialization failed");
        if (!actor->stopped)
            mark_worker_panic_locked(*actor, 0);
        if (!actor->stopped)
            require(stop_actor_locked(context, *actor));
    }
    publish_waiter(context, actor->init_waiter);
    notify_pipe_graph_locked(context, actor->graph);
}
void actor_control_v2(void *raw, size_t slot, uint64_t payload) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    require(slot && !payload);
    LocalActor *actor = nullptr;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        actor = actor_for_slot_locked(context, slot);
        require(actor && (actor->descriptor_v2 || actor->descriptor_pipe) && actor->stopped);
    }
    if (actor->retired)
        return;
    require(!active && !active_actor && !active_task &&
            ores_native_actor_scheduler_is_current_actor(context.scheduler, actor->ref));
    OresSourceGenericActorContextV1 invocation{&context, actor, nullptr};
    bool success = true;
    if (actor->records) {
        ores::source_bytes::Scope byte_scope(actor->bytes);
        actor_attach(*actor, false);
        active_actor = &invocation;
        success = actor_drop(invocation);
        active_actor = nullptr;
    }
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    actor->retired = true;
    actor->termination_failed = !success;
    if (!success)
        mark_worker_panic_locked(*actor, 0);
    if (!actor->init_completed) {
        actor->init_completed = true;
        actor->init_error = io_failure(ECANCELED, "actor stopped before initialization");
        publish_waiter(context, actor->init_waiter);
    }
    notify_pipe_graph_locked(context, actor->graph);
    for (auto &[id, request] : context.requests) {
        (void)id;
        if (context.actors.at(request->actor).ref.actor_slot == slot && !request->completed)
            fail_request(context, *request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(ECANCELED, "actor stopped"));
    }
    reap_abandoned_requests_locked(context);
}
void actor_receive_v2(OresSourceRootContextV1 &context, LocalActor &actor, Request &request) {
    require(actor.initialized && actor.descriptor_v2 && request.payload_v2 &&
            request.protocol < actor.descriptor_v2->protocol_count);
    ores::source_bytes::Scope byte_scope(actor.bytes);
    actor_attach(actor, false);
    OresSourceGenericActorContextV1 invocation{&context, &actor, &request};
    active_actor = &invocation;
    const auto &protocol = actor.descriptor_v2->protocols[request.protocol];
    const bool records = ores_record_region_scratch_begin_exclusive();
    const bool strings = records && ores_string_region_scratch_begin();
    bool arrays = false;
    bool success = false;
    try {
        arrays = strings && actor.descriptor_v2->scratch_begin(&invocation) == ORES_SOURCE_OP_OK;
        int64_t input = 0, output = 0;
        if (arrays && ores::source_transfer::thaw(protocol.payload, &actor.access, *request.payload_v2, input)) {
            success = actor.descriptor_v2->receive(&invocation, request.id, request.protocol, input, &output) ==
                      ORES_SOURCE_ROOT_COMPLETED;
            if (success && actor.descriptor_v2->unary) {
                ores::source_transfer::FrozenValue reply;
                success = ores::source_transfer::freeze_owned(protocol.reply, &actor.access, output, reply);
                if (success)
                    request.reply_v2 = std::move(reply);
            }
        }
    } catch (const std::exception &) {
        success = false;
    }
    if (arrays && actor.descriptor_v2->scratch_end(&invocation) != ORES_SOURCE_OP_OK)
        success = false;
    if (strings && !ores_string_region_scratch_end())
        success = false;
    if (records && !ores_record_region_scratch_end())
        success = false;
    active_actor = nullptr;
    actor_detach(actor);
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (!success || !request.reply_v2) {
        fail_request(context, request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(EIO, "actor receive failed or omitted reply"));
        if (!success && actor.under_workers) {
            mark_worker_panic_locked(actor, static_cast<uint64_t>(request.id));
            if (!actor.stopped)
                require(stop_actor_locked(context, actor));
        }
    } else {
        request.timed_out = request.timed_out || request.overdue();
        request.payload_v2.reset();
        request.completed = true;
        publish_waiter(context, request.waiter);
    }
    if (request.abandoned)
        context.requests.erase(request.id);
}
void arm_pipe_actor(OresSourceRootContextV1 &context, LocalActor &actor) {
    require(actor.pipe_generation != UINT64_MAX);
    OresNativeWakeTicket ticket{};
    const auto generation = ++actor.pipe_generation;
    require(ores_native_actor_scheduler_reserve_wake(context.scheduler, actor.ref, actor.ref, 1,
                                                     generation, 1, generation, &ticket));
    require(ores_native_actor_scheduler_transfer_wake(context.scheduler, ticket));
    if (!actor.pipe_retained.execution_id)
        require(ores_native_actor_scheduler_retain_current_data(context.scheduler, &actor.pipe_retained));
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    actor.pipe_ticket = ticket;
    if (actor.pipe_cancelled || actor.stop_requested || context.pipe_graphs.at(actor.graph).error)
        require(publish_wake(context, ticket, ORES_NATIVE_WAKE_CANCELLED) ==
                ORES_NATIVE_WAKE_PUBLISHED);
    else
        arm_local_pending_locked(context, actor.pipe_pending, ticket);
}
void finish_pipe_actor(OresSourceRootContextV1 &context, LocalActor &actor, Request &request,
                       bool success, bool cancelled, bool ordinary_throw) {
    if (actor.pipe_retained.execution_id) {
        require(ores_native_actor_scheduler_complete_retained_data(context.scheduler, actor.pipe_retained));
        actor.pipe_retained = {};
    }
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (actor.pipe_pending.kind == PendingKind::actor_request) {
        const auto waiting = context.requests.find(actor.pipe_pending.future);
        if (waiting != context.requests.end()) {
            waiting->second->waiter = {};
            if (waiting->second->completed)
                context.requests.erase(waiting);
            else
                waiting->second->abandoned = true;
        }
    }
    release_thread_waiter_locked(context, actor.pipe_pending);
    release_file_waiter_locked(context, actor.pipe_pending);
    actor.pipe_pending = {};
    actor.pipe_busy = false;
    actor.pipe_mail = 0;
    const auto mail_id = request.id;
    context.requests.erase(mail_id);
    auto &graph = context.pipe_graphs.at(actor.graph);
    if (!success && !ordinary_throw && !cancelled && !actor.pipe_cancelled && actor.under_workers) {
        mark_worker_panic_locked(actor, static_cast<uint64_t>(mail_id));
        actor.stop_requested = true;
    }
    if (!success || actor.pipe_cancelled)
        fail_pipe_graph_locked(context, graph, io_failure(EIO, "pipeline stage receive failed or cancelled"));
    if (actor.stop_requested && !actor.stopped)
        require(stop_actor_locked(context, actor));
    notify_pipe_graph_locked(context, graph.id);
}
void actor_receive_pipe(OresSourceRootContextV1 &context, LocalActor &actor, Request &request,
                        bool resume, bool cancelled) {
    require(actor.initialized && actor.descriptor_pipe && actor.pipe_busy && actor.pipe_mail == request.id);
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        cancelled = cancelled || actor.pipe_cancelled || actor.stop_requested || context.pipe_graphs.at(actor.graph).error.has_value();
    }
    ores::source_bytes::Scope byte_scope(actor.bytes);
    actor_attach(actor, false);
    OresSourceGenericActorContextV1 invocation{&context, &actor, &request};
    active_actor = &invocation;
    const auto &descriptor = *actor.descriptor_pipe;
    int64_t status = ORES_SOURCE_ROOT_FAILED;
    try {
        if (!resume) {
            actor.scratch_records = ores_record_region_scratch_begin_exclusive();
            actor.scratch_strings = actor.scratch_records && ores_string_region_scratch_begin();
            actor.scratch_arrays = actor.scratch_strings && descriptor.scratch_begin(&invocation) == ORES_SOURCE_OP_OK;
            int64_t input = 0;
            if (!cancelled && actor.scratch_arrays && request.payload_v2 &&
                ores::source_transfer::thaw(descriptor.input, &actor.access, *request.payload_v2, input))
                status = descriptor.receive(&invocation, request.id, input);
            request.payload_v2.reset();
        } else if (!cancelled)
            status = descriptor.resume(&invocation, request.id, actor.pipe_pending.pc);
        else
            descriptor.cancel(&invocation, request.id);
    } catch (const std::exception &) {
        status = ORES_SOURCE_ROOT_FAILED;
    }
    if (status == ORES_SOURCE_ROOT_SUSPENDED && actor.pipe_pending.kind != PendingKind::none && !actor.pipe_pending.completed) {
        active_actor = nullptr;
        actor_detach(actor);
        // An explicit suspension commits the turn; implicit output does not.
        if (actor.pipe_pending.kind != PendingKind::write)
            mail_publish(context, actor);
        arm_pipe_actor(context, actor);
        return;
    }
    bool healthy = actor.pipe_pending.kind == PendingKind::none;
    if (actor.scratch_arrays && descriptor.scratch_end(&invocation) != ORES_SOURCE_OP_OK)
        healthy = false;
    if (actor.scratch_strings && !ores_string_region_scratch_end())
        healthy = false;
    if (actor.scratch_records && !ores_record_region_scratch_end())
        healthy = false;
    const bool success = healthy && status == ORES_SOURCE_ROOT_COMPLETED;
    // A source throw on a pipe stage is handled as a checked graph
    // failure. Explicit panic or an unhealthy teardown is terminal.
    const bool ordinary_throw = healthy && status == ORES_SOURCE_ROOT_THROWN;
    actor.scratch_arrays = actor.scratch_strings = actor.scratch_records = false;
    active_actor = nullptr;
    actor_detach(actor);
    if (success)
        mail_publish(context, actor);
    else
        mail_discard(context, actor);
    finish_pipe_actor(context, actor, request, success, cancelled, ordinary_throw);
}
void actor_pipe_wake(OresSourceRootContextV1 &context, size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    LocalActor *actor = nullptr;
    Request *request = nullptr;
    bool cancelled = false, complete = false;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        actor = actor_for_slot_locked(context, slot);
        require(actor && actor->descriptor_pipe && actor->pipe_busy && actor->pipe_ticket.slot_generation == ticket.slot_generation &&
                actor->pipe_generation == ticket.continuation_generation);
        actor->pipe_ticket = {};
        request = context.requests.at(actor->pipe_mail).get();
        cancelled = outcome != ORES_NATIVE_WAKE_READY || actor->pipe_cancelled || actor->stop_requested ||
                    context.pipe_graphs.at(actor->graph).error.has_value();
        complete = !cancelled && complete_local_pending_locked(context, actor->pipe_pending);
    }
    if (cancelled || complete)
        actor_receive_pipe(context, *actor, *request, true, cancelled);
    else
        arm_pipe_actor(context, *actor);
}
void actor_turn(OresSourceRootContextV1 &context, size_t slot, uint64_t payload) {
    Request *request = nullptr;
    LocalActor *actor = nullptr;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        auto found = context.requests.find(static_cast<int64_t>(payload));
        require(found != context.requests.end());
        request = found->second.get();
        actor = &context.actors.at(request->actor);
        uint64_t sequence = 0;
        require(actor->ref.actor_slot == slot && !request->started && !request->completed &&
                ores_native_actor_scheduler_is_current_actor(context.scheduler, actor->ref));
        // A stop may arrive after the scheduler took this message and before its turn began.
        if (!ores_native_actor_scheduler_current_data_mail_sequence(context.scheduler, actor->ref, &sequence)) {
            fail_request(context, *request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(ECANCELED, "actor stopped"));
            if (request->abandoned)
                context.requests.erase(found);
            return;
        }
        require(sequence == request->sequence);
        request->started = true;
    }
    require(!active && !active_actor && !active_task);
    if (actor->descriptor_pipe) {
        actor_receive_pipe(context, *actor, *request, false, false);
        return;
    }
    if (actor->descriptor_v2) {
        actor_receive_v2(context, *actor, *request);
        return;
    }
    ores::source_bytes::Scope byte_scope(actor->bytes);
    require(ores_string_region_begin(0) == 0 && ores_record_region_begin() == 0);
    OresSourceGenericActorContextV1 invocation{&context, actor, request};
    active_actor = &invocation;
    int64_t payload_value = 0, reply_value = 0;
    int64_t status = ORES_SOURCE_ROOT_FAILED;
    try {
        if (materialize(request->payload, payload_value)) {
            status = actor->descriptor->receive(&invocation, request->id, payload_value, &reply_value);
            if (status == ORES_SOURCE_ROOT_COMPLETED && actor->descriptor->unary) {
                TransferValue reply;
                if (snapshot(actor->descriptor->reply, reply_value, reply))
                    request->reply = std::move(reply);
                else
                    status = ORES_SOURCE_ROOT_FAILED;
            }
        }
    } catch (const std::exception &) {
        status = ORES_SOURCE_ROOT_FAILED;
    }
    active_actor = nullptr;
    const bool records_healthy = ores_record_region_end() == 0;
    const bool strings_healthy = ores_string_region_end() == 0;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (status != ORES_SOURCE_ROOT_COMPLETED || !records_healthy || !strings_healthy || !request->reply) {
            fail_request(context, *request, ORES_SOURCE_REQUEST_REPLY_ERROR,
                         io_failure(EIO, "actor receive failed or omitted reply"));
            if (actor->under_workers && (status != ORES_SOURCE_ROOT_COMPLETED || !records_healthy || !strings_healthy)) {
                mark_worker_panic_locked(*actor, static_cast<uint64_t>(request->id));
                if (!actor->stopped)
                    require(stop_actor_locked(context, *actor));
            }
        } else {
            request->timed_out = request->timed_out || request->overdue();
            request->completed = true;
            request->payload = {};
            publish_waiter(context, request->waiter);
        }
        if (request->abandoned)
            context.requests.erase(request->id);
    }
}
void child_failure(void *raw, size_t slot, OresNativeActorTerminalFailure terminal) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    require(slot == context.root.actor_slot ||
            (context.workers.scheduler_domain && slot == context.workers.actor_slot));
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (same_actor_ref(context.workers, terminal.child)) {
        require(slot == context.root.actor_slot && terminal.kind == ORES_NATIVE_CONTROL_STOPPED
            && !terminal.failure_code && !terminal.correlation && !context.workers_terminal_delivered
            && ores_native_actor_scheduler_poll_done(context.scheduler, terminal.child)
            && same_actor_ref(ores_native_vm_supervisor_of(context.vm, ORES_NATIVE_VM_MAIN, terminal.child), context.root));
        context.workers_terminal_delivered = true;
        context.finished.notify_all();
        return;
    }
    for (auto &[handle, actor] : context.actors) {
        if (!same_actor_ref(actor.ref, terminal.child))
            continue;
        require(slot == (actor.under_workers ? context.workers.actor_slot : context.root.actor_slot));
        if (actor.under_workers) {
            require(actor.terminal_finalized && actor.terminal_published && !actor.terminal_delivered
                && actor.stopped && terminal.kind == actor.terminal_kind
                && terminal.correlation == actor.terminal_correlation
                && terminal.failure_code == (actor.terminal_kind == ORES_NATIVE_CONTROL_PANIC ? EIO : 0)
                && actor_finished(context, actor)
                && same_actor_ref(ores_native_vm_supervisor_of(context.vm, ORES_NATIVE_VM_MAIN, actor.ref), context.workers));
            actor.terminal_delivered = true;
            context.finished.notify_all();
        }
        actor.stopped = true;
        for (auto &[id, request] : context.requests) {
            (void)id;
            if (request->actor == handle && !request->started && !request->completed)
                fail_request(context, *request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(EIO, "actor failure"));
        }
        reap_abandoned_requests_locked(context);
        return;
    }
    require(false); // A receipt must belong to a registered exact child.
}
// A turn of the workers supervisor: an isolated child of it has ended.
void isolated_child_ended(OresSourceRootContextV1 &context, int64_t id) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &actor = context.actors.at(id);
    require(actor.isolated && actor.under_workers && actor.stopped && actor.terminal_finalized && !actor.terminal_delivered &&
            actor_finished(context, actor) && ores_native_actor_scheduler_is_current_actor(context.scheduler, context.workers));
    actor.terminal_delivered = true;
    context.finished.notify_all();
}
// The existing launcher's retirement observation publishes authenticated
// receipts only. Policy/CONTROL dispatch runs on the supervisor's carrier.
void publish_worker_notices(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    // Runs at each end of an actor, so it does not look at all that ever were.
    for (auto *const supervised : context.supervised) {
        auto &actor = *supervised;
        if (actor.terminal_published || !actor.stopped
                || !actor_finished(context, actor))
            continue;
        require(!(actor.descriptor_v2 || actor.descriptor_pipe) || actor.retired);
        require(!actor.records && !actor.strings && !actor.storage);
        if (actor.isolated) {
            // The supervisor is in another pool: this queues a turn for it there.
            actor.terminal_finalized = true;
            actor.terminal_published = ores_native_actor_scheduler_try_send(
                context.scheduler, context.workers, static_cast<uint64_t>(actor.id)) == ORES_NATIVE_SEND_ACCEPTED;
            continue;
        }
        if (!actor.terminal_finalized) {
            require(ores_native_vm_confirm_supervised_finalized(context.vm, ORES_NATIVE_VM_MAIN, actor.ref));
            actor.terminal_finalized = true;
        }
        OresNativeActorTerminalFailure terminal{actor.terminal_kind, actor.ref,
            actor.terminal_kind == ORES_NATIVE_CONTROL_PANIC ? static_cast<uint64_t>(EIO) : 0,
            actor.terminal_correlation};
        actor.terminal_published = ores_native_vm_publish_supervised_failure(
            context.vm, ORES_NATIVE_VM_MAIN, terminal);
    }
}
std::string actor_receipt_identity(OresNativeActorRef actor) {
    return "{\"domain\":" + std::to_string(actor.scheduler_domain)
        + ",\"slot\":" + std::to_string(actor.actor_slot)
        + ",\"generation\":" + std::to_string(actor.generation) + "}";
}
// Optional trusted-host evidence, written after the VM and all CONTROL
// callbacks have retired. Never writes to the guest's stdout/stderr.
void write_workers_receipt(const OresSourceRootContextV1 &context) {
    if (!context.config.workers_receipt)
        return;
    std::string text = "{\"root\":" + actor_receipt_identity(context.root)
        + ",\"workers\":" + actor_receipt_identity(context.workers)
        + ",\"workers_terminal_delivered\":" + (context.workers_terminal_delivered ? "true" : "false")
        + ",\"children\":[";
    bool first = true;
    for (const auto &[handle, actor] : context.actors) {
        if (!actor.under_workers)
            continue;
        require(actor.terminal_finalized && actor.terminal_published && actor.terminal_delivered);
        if (!first)
            text += ',';
        first = false;
        const char *kind = actor.terminal_kind == ORES_NATIVE_CONTROL_PANIC ? "panic"
            : actor.terminal_kind == ORES_NATIVE_CONTROL_CANCELLED ? "cancelled" : "stopped";
        text += "{\"handle\":" + std::to_string(handle)
            + ",\"child\":" + actor_receipt_identity(actor.ref)
            + ",\"parent\":" + actor_receipt_identity(context.workers)
            + ",\"kind\":\"" + kind + "\",\"correlation\":" + std::to_string(actor.terminal_correlation)
            + ",\"physical_done\":true,\"finalized\":true,\"delivered\":true}";
    }
    text += "]}\n";

    const std::string &path = *context.config.workers_receipt;
    Fd directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory)
        throw std::runtime_error("worker supervisor receipt directory");
    size_t index = 1;
    for (;;) {
        const auto next = path.find('/', index);
        const std::string name = path.substr(index, next == std::string::npos ? next : next - index);
        if (next == std::string::npos) {
            const int fd = ::openat(directory.get(), name.c_str(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0)
                throw std::runtime_error("worker supervisor receipt open");
            size_t offset = 0;
            while (offset < text.size()) {
                const auto count = ::write(fd, text.data() + offset, text.size() - offset);
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    break;
                offset += static_cast<size_t>(count);
            }
            if (::close(fd) != 0 || offset != text.size()) {
                (void)::unlinkat(directory.get(), name.c_str(), 0);
                throw std::runtime_error("worker supervisor receipt write");
            }
            return;
        }
        Fd child(::openat(directory.get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!child)
            throw std::runtime_error("worker supervisor receipt directory");
        directory = std::move(child);
        index = next + 1;
    }
}
bool complete_pending(OresSourceRootContextV1 &context, Pending &pending) {
    if (pending.completed)
        return true;
    if (local_pending(pending.kind)) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        return complete_local_pending_locked(context, pending);
    }
    if (pending.kind == PendingKind::sleep) {
        pending.completed = now_ns() >= pending.deadline;
        if (pending.completed)
            ATTO_SCHEDULE_RECORD("H %lld %d 0", (long long)pending.owner_task, static_cast<int>(pending.kind));
        return pending.completed;
    }
    if (pending.kind == PendingKind::net_accept || pending.kind == PendingKind::net_read ||
        pending.kind == PendingKind::net_write) {
        using namespace ores::source_tcp;
        ATTO_SCHEDULE_RECORD("H %lld %d 0", (long long)pending.owner_task, static_cast<int>(pending.kind));
        Error error;
        Progress progress;
        if (pending.kind == PendingKind::net_accept)
            progress = context.network.accept(pending.net_handle, pending.owner_task, pending.net_result, error);
        else if (pending.kind == PendingKind::net_read)
            progress = context.network.read(pending.net_handle, pending.owner_task, pending.max_read_bytes,
                                            pending.network_bytes, error);
        else
            progress = context.network.write(pending.net_handle, pending.owner_task, pending.network_bytes,
                                             pending.offset, error);
        if (progress == Progress::parked)
            return false;
        if (progress == Progress::failed)
            pending.write_error = Failure{error.code, std::move(error.message)};
        pending.completed = true;
        return true;
    }
    if (pending.kind == PendingKind::read) {
        if (pending.plan || !pending.inline_streams.empty()) {
            auto &streams = pending.plan ? context.plans.at(pending.plan).streams : pending.inline_streams;
            auto &cursor = pending.plan ? context.plans.at(pending.plan).cursor : pending.inline_cursor;
            for (size_t i = 0; i < streams.size(); ++i) {
                const size_t ordinal = (cursor + i) % streams.size();
                auto line = poll_line(context.streams.at(streams[ordinal]));
                if (!line)
                    continue;
                line->ordinal = ordinal;
                cursor = (ordinal + 1) % streams.size();
                pending.line = std::move(line);
                pending.completed = true;
                return true;
            }
        } else {
            pending.line = poll_line(context.streams.at(pending.stream));
            if (pending.line) {
                if (pending.line->kind == ORES_SOURCE_LINE_VALUE && pending.line->text.size() > pending.max_read_bytes)
                    pending.line = LineResult{ORES_SOURCE_LINE_ERROR, 0, {}, io_failure(EOVERFLOW, "stream item exceeds subscription bound")};
                pending.completed = true;
            }
        }
        return pending.completed;
    }
    if (pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(pending.fd);
        if (owner != context.output_owners.end() && owner->second != pending.owner_task)
            return false;
        context.output_owners.emplace(pending.fd, pending.owner_task);
        const auto finish = [&] {
            context.output_owners.erase(pending.fd);
            pending.completed = true;
            return true;
        };
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            if (pending.offset == pending.output.size()) {
                return finish();
            }
            if (now_ns() >= pending.deadline) {
                pending.write_error = io_failure(ETIMEDOUT, "write endpoint deadline");
                return finish();
            }
            const auto count = ::write(pending.fd, pending.output.data() + pending.offset,
                                       pending.output.size() - pending.offset);
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return false;
                pending.write_error = io_failure(errno, "write endpoint");
                return finish();
            }
            if (!count) {
                pending.write_error = io_failure(EIO, "write endpoint made no progress");
                return finish();
            }
            pending.offset += static_cast<size_t>(count);
        }
    }
    return false;
}
void arm_readiness(OresSourceRootContextV1 &context, Pending &pending, OresNativeWakeTicket ticket) {
    auto *const scheduler = own_scheduler(context, ticket.target);
    if (pending.kind == PendingKind::sleep) {
        const auto now = now_ns();
        const auto remaining = pending.deadline > now ? pending.deadline - now : 1;
        if (!ores_native_actor_scheduler_arm_wake_timer(scheduler, ticket, remaining))
            (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_FAILED);
        return;
    }
    if (pending.kind == PendingKind::net_accept || pending.kind == PendingKind::net_read ||
        pending.kind == PendingKind::net_write) {
        const auto fd = context.network.descriptor(pending.net_handle, pending.owner_task);
        const auto direction =
            pending.kind == PendingKind::net_write ? ORES_NATIVE_IO_WRITABLE : ORES_NATIVE_IO_READABLE;
        if (fd < 0 || !ores_native_actor_scheduler_arm_wake_io(scheduler, ticket, fd, direction))
            (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_FAILED);
        return;
    }
    if (local_pending(pending.kind)) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        arm_local_pending_locked(context, pending, ticket);
    } else if (pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(pending.fd);
        if (owner != context.output_owners.end() && owner->second != pending.owner_task) {
            if (!ores_native_actor_scheduler_arm_wake_timer(scheduler, ticket, tail_check_ns))
                (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_FAILED);
            return;
        }
        const uint64_t now = now_ns();
        const auto remaining = pending.deadline > now ? pending.deadline - now : 1;
        require(ores_native_actor_scheduler_arm_wake_io_timeout(
            scheduler, ticket, pending.fd, ORES_NATIVE_IO_WRITABLE, remaining));
    } else {
        bool stdin_watch = false, tail_watch = false;
        const auto inspect = [&](int64_t stream) {
            if (context.streams.at(stream).stdin_stream)
                stdin_watch = true;
            else
                tail_watch = true;
        };
        if (pending.plan)
            for (auto stream : context.plans.at(pending.plan).streams)
                inspect(stream);
        else if (!pending.inline_streams.empty())
            for (auto stream : pending.inline_streams)
                inspect(stream);
        else
            inspect(pending.stream);
        if (stdin_watch && tail_watch)
            require(ores_native_actor_scheduler_arm_wake_io_timeout(
                scheduler, ticket, context.stdio[0], ORES_NATIVE_IO_READABLE, tail_check_ns));
        else if (stdin_watch)
            require(ores_native_actor_scheduler_arm_wake_io(scheduler, ticket, context.stdio[0],
                                                            ORES_NATIVE_IO_READABLE));
        else
            require(ores_native_actor_scheduler_arm_wake_timer(scheduler, ticket, tail_check_ns));
    }
}
void arm_pending(OresSourceRootContextV1 &context) {
    require(context.pending.kind != PendingKind::none && !context.pending.completed &&
            context.generation != UINT64_MAX);
    OresNativeWakeTicket ticket{};
    ++context.generation;
    require(ores_native_actor_scheduler_reserve_wake(context.scheduler, context.root, context.root, 1,
                                                     context.generation, 1, context.generation, &ticket));
    require(ores_native_actor_scheduler_transfer_wake(context.scheduler, ticket));
    if (!context.retained.execution_id)
        require(ores_native_actor_scheduler_retain_current_data(context.scheduler, &context.retained));
    {
        std::lock_guard<std::mutex> lock(context.wake_mutex);
        context.ticket = ticket;
        if (root_interrupted(context) || stops_new_wait(context, nullptr)) {
            require(publish_wake(context, ticket, ORES_NATIVE_WAKE_CANCELLED) == ORES_NATIVE_WAKE_PUBLISHED);
            return;
        }
        arm_readiness(context, context.pending, ticket);
    }
}
bool task_on_lane(const OresSourceTaskContextV1 &task) {
    return task.home ? ores_native_actor_scheduler_is_current_actor(actor_scheduler(*task.owner, *task.home), task.home->ref)
                     : ores_native_actor_scheduler_is_current_actor(task.owner->scheduler, task.owner->root);
}
// Only operations that are safe away from the root's lane pass mail_frames.
OresSourceRootContextV1 *request_caller(int64_t &task_id, Pending *&pending, bool mail_frames = false) {
    if (auto *context = current()) {
        task_id = 0;
        pending = &context->pending;
        return context;
    }
    if (active_actor && active_actor->actor->descriptor_pipe && active_actor->request &&
        ores_native_actor_scheduler_is_current_actor(active_actor->owner->scheduler, active_actor->actor->ref)) {
        task_id = -active_actor->actor->id;
        pending = &active_actor->actor->pipe_pending;
        return active_actor->owner;
    }
    if (active_task && !active_task->completed && (active_task->home ? mail_frames : task_may_operate(*active_task)) &&
        task_on_lane(*active_task)) {
        task_id = active_task->id;
        pending = &active_task->pending;
        return active_task->owner;
    }
    return nullptr;
}
// What a general actor's frame creates goes in the actor's own heap.
const AttoRegionMemoryV1 *task_memory(const OresSourceTaskContextV1 &task);
void task_attach(OresSourceTaskContextV1 &task, bool first) {
    const auto *memory = task_memory(task);
    atto_int_array_region_memory(memory);
    if (first) {
        require(ores_string_region_begin_in(memory) == 0);
        require(ores_record_region_root_create_in(&task.records, memory));
    } else
        require(ores_string_region_attach(&task.strings));
    require(ores_record_region_root_attach(task.records));
}
void task_detach(OresSourceTaskContextV1 &task) {
    atto_int_array_region_memory(nullptr);
    require(ores_record_region_root_detach(task.records));
    task.strings = ores_string_region_detach(string_bytes, string_handles);
    require(task.strings != nullptr);
}
void task_arm(OresSourceTaskContextV1 &task) {
    auto &context = *task.owner;
    require(task.generation != UINT64_MAX);
    OresNativeWakeTicket ticket{};
    const auto generation = ++task.generation;
    require(ores_native_actor_scheduler_reserve_wake(context.scheduler, context.root, context.root,
                static_cast<uint64_t>(task.id) + 2, generation, 1, generation, &ticket));
    require(ores_native_actor_scheduler_transfer_wake(context.scheduler, ticket));
    // The main thread ends overdue cleanup through this ticket.
    std::lock_guard<std::mutex> lock(context.wake_mutex);
    task.ticket = ticket;
    const bool stops = !task.deferred_completion && stops_new_wait(context, &task);
    const bool interrupted = stops || (task.unwinding.cleans() ? context.cleanup_over.load(std::memory_order_acquire)
                                                               : task.cancelled && !task.deferred_completion);
    if (interrupted)
        (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_CANCELLED);
    else
        arm_readiness(context, task.pending, ticket);
}
void cancel_task_pipes_locked(OresSourceRootContextV1 &context, int64_t owner) {
    for (auto &[id, graph] : context.pipe_graphs) {
        (void)id;
        if (graph.owner_task == owner && !graph.consumed) {
            graph.waiter = {};
            fail_pipe_graph_locked(context, graph, io_failure(ECANCELED, "pipeline owner cancelled"));
        }
    }
    for (auto &[id, actor] : context.actors) {
        (void)id;
        if (actor.descriptor_pipe && actor.owner_task == owner && !actor.stopped && !actor.stop_requested)
            require(stop_actor_locked(context, actor));
    }
}
void task_finish(OresSourceTaskContextV1 &task, bool success, int64_t result) {
    auto &context = *task.owner;
    if (!task.scope_stack.empty())
        success = false;
    std::optional<TransferValue> snapshot_value;
    std::optional<ores::source_transfer::FrozenValue> recursive;
    if (success && task.result_layout) {
        ores::source_transfer::FrozenValue value;
        if (ores::source_transfer::freeze_owned(*task.result_layout, &task.access, result, value))
            recursive = std::move(value);
    } else if (success) {
        TransferValue value;
        if (snapshot(task.result_shape, result, value))
            snapshot_value = std::move(value);
    }
    if (task.retire && task.guest_prepared)
        task.retire(&task);
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        // The pending graph receipt owns a waiter into this graph table.
        // Revoke it before retiring the graph, including STOP/SIGTERM races
        // where all stages finish before the cancelled task gets its turn.
        abandon_task_pending_locked(context, task);
        abandon_task_requests_locked(context, task.id);
        stop_request_actors_locked(context, task, !success);
        require(pipe_children_done(context, task.id));
        for (auto graph = context.pipe_graphs.begin(); graph != context.pipe_graphs.end();) {
            if (graph->second.owner_task == task.id) {
                for (const auto stage : graph->second.stages)
                    context.actors.at(stage).graph = 0;
                const auto stream = context.streams.find(graph->second.stream);
                if (stream != context.streams.end())
                    stream->second.lease = 0;
                graph = context.pipe_graphs.erase(graph);
            } else
                ++graph;
        }
    }
    if (task.scratch) {
        (void)ores_record_region_scratch_end();
        (void)ores_string_region_scratch_end();
        task.scratch = false;
    }
    for (auto i = context.stream_leases.begin(); i != context.stream_leases.end();) {
        if (i->second.owner_task == task.id) {
            context.streams.at(i->second.stream).lease = 0;
            i = context.stream_leases.erase(i);
        } else
            ++i;
    }
    for (auto i = context.plans.begin(); i != context.plans.end();) {
        if (i->second.owner_task == task.id)
            i = context.plans.erase(i);
        else
            ++i;
    }
    for (auto i = context.streams.begin(); i != context.streams.end();) {
        if (i->second.owner_task == task.id) {
            if (i->second.stdin_stream)
                context.stdin_handle = 0;
            i = context.streams.erase(i);
        } else
            ++i;
    }
#if ATTO_SOURCE_SQLITE
    task.statements.clear();
    task.connections.clear();
#endif
    if (task.pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(task.pending.fd);
        if (owner != context.output_owners.end() && owner->second == task.id)
            context.output_owners.erase(owner);
    }
    require(ores_record_region_root_detach(task.records));
    require(ores_record_region_root_drop(task.records));
    task.records = nullptr;
    const bool healthy = ores_string_region_end() == 0;
    task.bytes.clear();
    context.network.retire_owner(task.id);
    std::free(task.storage);
    task.storage = nullptr;
    std::free(task.frames.data);
    task.frames = {};
    task.captures.clear();
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    for (const auto &[id, child] : context.tasks) {
        (void)id;
        if (!success || child->owner_task != task.id || !unheard(*child))
            continue;
        recursive.reset();
        snapshot_value.reset();
        task.raised = child->raised;
        if (!child->panicked)
            task.guest_error = child->error;
        break;
    }
    if (recursive && healthy)
        task.result_v2 = std::move(recursive);
    else if (snapshot_value && healthy)
        task.result = std::move(snapshot_value);
    else if (task.guest_error && !task.cancelled && !task.stopped)
        task.error = std::move(task.guest_error);
    else {
        task.error = io_failure(ECANCELED, "task failed or cancelled");
        task.raised = false;
        task.panicked = !task.cancelled && !task.stopped;
    }
    task.guest_error.reset();
    task.operation_failure.reset();
    ATTO_SCHEDULE_RECORD("J %lld", (long long)task.id);
    task.completed = true;
    abandon_task_pending_locked(context, task);
    discard_threads_locked(context, task.id);
    require(children_finished(context, task.id));
    retire_scope_channels_locked(context, task.id);
    for (auto child = context.tasks.begin(); child != context.tasks.end();) {
        if (child->second->owner_task != task.id)
            ++child;
        else if (child->second->operation && !child->second->completed)
            orphan_started_locked(*child++->second);
        else
            child = context.tasks.erase(child);
    }
    for (auto scope = context.scopes.begin(); scope != context.scopes.end();) {
        if (scope->second.owner_task == task.id)
            scope = context.scopes.erase(scope);
        else
            ++scope;
    }
    if (task.owner_task) {
        const auto parent = context.tasks.find(task.owner_task);
        require(parent != context.tasks.end());
        if (children_finished(context, task.owner_task))
            publish_waiter(context, parent->second->children_waiter);
    } else if (children_finished(context, 0))
        publish_waiter(context, context.drain_waiter); // main may have returned already
    publish_waiter(context, task.waiter);
    if (task.scope_id) {
        const auto scope = context.scopes.find(task.scope_id);
        if (scope != context.scopes.end()) {
            if (child_fails_scope(scope->second, task))
                stop_scope_locked(context, scope->second);
            if (scope->second.finishing && scope_finished(context, scope->second))
                publish_waiter(context, scope->second.waiter);
        }
    }
    notify_local_waits(context);
    context.finished.notify_all();
}
// How a join ends for a task without a result. A thrown error goes to the
// awaiter, a raised one to the parent task, and a panic fails the parent.
int32_t failed_task_status(const OresSourceTaskContextV1 &task, OresSourceErrorV1 &error) {
    if (task.panicked || !task.error || !publish_failure(*task.error, error))
        return ORES_SOURCE_OP_DENIED;
    return task.raised ? ORES_SOURCE_OP_RAISED : ORES_SOURCE_OP_ERROR;
}
void erase_retired_task_locked(OresSourceRootContextV1 &context,
                               std::map<int64_t, std::unique_ptr<OresSourceTaskContextV1>>::iterator found) {
    const auto &task = *found->second;
    require(task.completed);
    if (task.scope_id) {
        const auto scope = context.scopes.find(task.scope_id);
        if (scope != context.scopes.end())
            scope->second.children.erase(task.id);
    }
    context.tasks.erase(found);
}
void task_turn(OresSourceTaskContextV1 &task, bool resume, bool cancelled) {
    require(!active && !active_actor && !active_task);
    active_task = &task;
    auto &context = *task.owner;
    std::optional<ores::source_bytes::Scope> byte_scope;
    byte_scope.emplace(task.bytes);
    task_attach(task, !task.started);
    task.started = true;
    int64_t status = ORES_SOURCE_ROOT_FAILED, value = 0;
    const auto pc = task.pending.pc;
    bool stopping = cancelled || task.cancelled || process_stops(context, task);
    task.stopped |= stopping;
    if (stopping && resume && !task.deferred_completion) {
        if (begin_cleanup(context, task)) {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            abandon_task_pending_locked(context, task);
        }
        stopping = !cleaning(context, task);
    }
    if (task.deferred_completion) {
        // The source callback already finished. The detached task region
        // still owns its result; never resume its guest frame a second time.
        if (stopping)
            task.deferred_success = false;
        status = task.deferred_success ? ORES_SOURCE_ROOT_COMPLETED : ORES_SOURCE_ROOT_FAILED;
        value = task.deferred_value;
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        abandon_task_pending_locked(context, task);
    } else if (!stopping) {
        try {
            if (!resume) {
                task.guest_prepared = !task.prepare_v2 || task.prepare_v2(&task, &task.access) == ORES_SOURCE_OP_OK;
            }
            if (task.guest_prepared)
                status = resume ? task.resume(&task, pc, &value) : task.init(&task, &value);
        } catch (const std::exception &) {
            status = ORES_SOURCE_ROOT_FAILED;
        }
        if ((status == ORES_SOURCE_ROOT_THROWN || status == ORES_SOURCE_ROOT_RAISED) &&
            task.pending.kind == PendingKind::none) {
            task.guest_error = guest_failure(value);
            task.raised = status == ORES_SOURCE_ROOT_RAISED;
        }
    }
    if (status == ORES_SOURCE_ROOT_SUSPENDED && task.pending.kind != PendingKind::none &&
        !task.pending.completed) {
        ATTO_SCHEDULE_RECORD("K %lld %d %lld", (long long)task.id, static_cast<int>(task.pending.kind),
                             schedule_object(task.pending));
        task_detach(task);
        task_arm(task);
    } else {
        bool descendants_pending = false;
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            const bool pipe_pending = !pipe_children_done(context, task.id);
            give_back_locked(context, task.id);
            if (pipe_pending || !children_finished(context, task.id)) {
                if (!task.deferred_completion) {
                    task.deferred_completion = true;
                    task.deferred_success = status == ORES_SOURCE_ROOT_COMPLETED
                        && task.pending.kind == PendingKind::none;
                    task.deferred_value = value;
                }
                // Closing the task's lexical descendants is not cancellation
                // of a successful source return. External STOP still revokes
                // the result before it can be published.
                cancel_children_locked(context, task.id);
                if (pipe_pending)
                    cancel_task_pipes_locked(context, task.id);
                abandon_task_pending_locked(context, task);
                task.pending.kind = pipe_pending ? PendingKind::pipe_retire : PendingKind::task_children;
                task.pending.future = task.id;
                task.pending.owner_task = task.id;
                descendants_pending = true;
            }
        }
        if (descendants_pending) {
            task_detach(task);
            task_arm(task);
        } else
            task_finish(task, status == ORES_SOURCE_ROOT_COMPLETED && task.pending.kind == PendingKind::none, value);
    }
    active_task = nullptr;
    byte_scope.reset();
    if (task.result_discarded && task.completed && !unheard(task)) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        erase_retired_task_locked(context, context.tasks.find(task.id));
    }
}
// Ends a request with what the actor answered, or with why it has no answer.
void mail_answered_locked(OresSourceRootContextV1 &context, int64_t id, std::optional<ores::source_transfer::FrozenValue> reply,
                          const char *why) {
    const auto found = context.requests.find(id);
    if (found == context.requests.end() || found->second->completed)
        return;
    auto &request = *found->second;
    if (!reply)
        fail_request(context, request, ORES_SOURCE_REQUEST_REPLY_ERROR, io_failure(ECANCELED, why));
    else {
        request.timed_out = request.timed_out || request.overdue();
        request.reply_v2 = std::move(reply);
        request.completed = true;
        publish_waiter(context, request.waiter);
    }
    if (request.abandoned)
        context.requests.erase(found);
}
struct MailAnswersTold {
    OresSourceRootContextV1 &context;
    ~MailAnswersTold() {
        std::vector<MailAnswer::Lost> lost;
        {
            std::lock_guard<std::mutex> guard(context.answers_mutex);
            lost.swap(context.lost_answers);
        }
        if (lost.empty())
            return;
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        for (const auto &[id, why] : lost)
            mail_answered_locked(context, id, std::nullopt, why);
    }
};
void scheduled_task(void *raw, size_t slot, uint64_t handle) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    require(slot == 0);
    auto &task = *context.tasks.at(static_cast<int64_t>(handle));
    task_turn(task, false, false);
}
void cancelled_task(void *raw, size_t slot, uint64_t handle) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    require(slot == 0);
    auto &task = *context.tasks.at(static_cast<int64_t>(handle));
    task_turn(task, false, true);
}
bool mark_readiness_failure(OresSourceRootContextV1 &context, Pending &pending) {
    if (pending.kind == PendingKind::net_accept || pending.kind == PendingKind::net_read ||
        pending.kind == PendingKind::net_write || pending.kind == PendingKind::sleep) {
        pending.write_error = io_failure(EIO, "TCP/timer readiness failed");
        pending.completed = true;
        return true;
    }
    if (pending.kind == PendingKind::read) {
        size_t ordinal = 0;
        if (pending.plan || !pending.inline_streams.empty()) {
            const auto &streams = pending.plan ? context.plans.at(pending.plan).streams : pending.inline_streams;
            const auto cursor = pending.plan ? context.plans.at(pending.plan).cursor : pending.inline_cursor;
            const auto stdin = std::find(streams.begin(), streams.end(), context.stdin_handle);
            ordinal = stdin == streams.end() ? cursor : static_cast<size_t>(stdin - streams.begin());
        }
        pending.line = LineResult{ORES_SOURCE_LINE_ERROR, ordinal, {}, io_failure(EIO, "read readiness failed")};
    } else if (pending.kind == PendingKind::write) {
        pending.write_error = io_failure(EIO, "write readiness failed");
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(pending.fd);
        if (owner != context.output_owners.end() && owner->second == pending.owner_task)
            context.output_owners.erase(owner);
    } else if (pending.kind == PendingKind::pipe_graph) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        auto &graph = context.pipe_graphs.at(pending.future);
        graph.waiter = {};
        fail_pipe_graph_locked(context, graph, io_failure(EIO, "pipeline readiness failed"));
        pending.completed = false;
        return true;
    } else if (pending.kind == PendingKind::mixed_select) {
        size_t chosen = pending.mixed_arms.size();
        for (size_t offset = 0; offset < pending.mixed_arms.size(); ++offset) {
            const auto ordinal = (pending.inline_cursor + offset) % pending.mixed_arms.size();
            const auto &arm = pending.mixed_arms[ordinal];
            if (arm.kind != ORES_SOURCE_SELECT_STREAM)
                continue;
            chosen = ordinal;
            if (context.streams.at(arm.capability).stdin_stream)
                break;
        }
        if (chosen == pending.mixed_arms.size())
            return false;
        pending.mixed_ordinal = chosen;
        pending.future = pending.mixed_arms[chosen].capability;
        pending.line = LineResult{ORES_SOURCE_LINE_ERROR, chosen, {}, io_failure(EIO, "read readiness failed")};
    } else
        return false;
    pending.completed = true;
    return true;
}
void task_wake(OresSourceRootContextV1 &context, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    const auto handle = static_cast<int64_t>(ticket.continuation_slot - 2);
    auto &task = *context.tasks.at(handle);
    require(task.ticket.slot_generation == ticket.slot_generation && task.generation == ticket.continuation_generation);
    {
        std::lock_guard<std::mutex> lock(context.wake_mutex);
        task.ticket = {};
    }
    const bool stops = stop_due(context, &task) != 0; // then the wake was the scope's
    if ((!cleaning(context, task) && ((outcome == ORES_NATIVE_WAKE_CANCELLED && !stops) || task.cancelled ||
                                     process_stops(context, task))) ||
        (outcome != ORES_NATIVE_WAKE_READY && !stops && !mark_readiness_failure(context, task.pending))) {
        task_turn(task, true, true);
        return;
    }
    if (const auto scope = stop_due(context, &task)) {
        if (!ready_before_stop(context, &task, outcome)) {
            const auto pc = task.pending.pc;
            {
                std::lock_guard<std::mutex> guard(context.mailbox_mutex);
                abandon_task_pending_locked(context, task);
            }
            task.pending.pc = pc;
            stop_body(context, &task, scope);
        }
        task_turn(task, true, false);
        return;
    }
    if (complete_pending(context, task.pending))
        task_turn(task, true, false);
    else
        task_arm(task);
}
void attach(OresSourceRootContextV1 &context) {
    require(ores_string_region_attach(&context.strings));
    require(ores_record_region_root_attach(context.records));
}
void detach(OresSourceRootContextV1 &context) {
    require(ores_record_region_root_detach(context.records));
    context.strings = ores_string_region_detach(string_bytes, string_handles);
    require(context.strings != nullptr);
}
// Takes back the slot of an ended actor: 1 if it is free now, -1 if its last turn is
// just returning, 0 if something else still needs it.
int reclaim_slot_locked(OresSourceRootContextV1 &context, OresNativeActorRef ref) {
    const int reclaimed = ores_native_actor_scheduler_reclaim_ended_leaf_v1(context.scheduler, ref);
    if (reclaimed > 0) {
        // No reference is left that could be taken for the slot's next actor.
        const auto slot = ref.actor_slot;
        auto &slots = slot < context.mail_slots.size() && context.mail_slots[slot] ? context.mail_slots : context.request_slots;
        auto &ended = *std::exchange(slots[slot], nullptr);
        ended.ref = {};
        ended.lease = nullptr;
        context.free_slots.push_back(slot);
    }
    return reclaimed;
}
// Ended request actors give up the actor images that their code is in.
[[maybe_unused]] void release_ended_images_locked(OresSourceRootContextV1 &context) {
    for (auto left = context.ended_slots.size(); left; --left) {
        const auto ref = context.ended_slots.front();
        context.ended_slots.pop_front();
        const auto *actor = ref.actor_slot < context.request_slots.size() ? context.request_slots[ref.actor_slot] : nullptr;
        if (!actor || !actor->lease || reclaim_slot_locked(context, ref) <= 0)
            context.ended_slots.push_back(ref);
    }
}
#include "NativeSourceMailActorsV1.inc"
#include "AttoSourceActorPoolTurnsV1.inc"
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
// No lane runs any more.
void write_actor_events(const OresSourceRootContextV1 &context) {
    if (context.config.actor_events < 0)
        return;
    MailEventFile file;
    for (const auto &image : context.mail_unloaded_images)
        file.image(image.id, image.sha256, image.sites);
    for (const auto &image : context.mail_images)
        file.image(image->id, image->library ? image->sha256 : context.config.actor_events_program, image->sites);
    file.add(0, "main", context.mail_events);
    for (const auto &[id, actor] : context.actors)
        if (actor.mail)
            file.add(id, actor.mail->name, actor.mail->events);
    const bool written = file.write(context.config.actor_events);
    if (::close(context.config.actor_events) || !written)
        throw std::runtime_error("cannot write the actor events");
}
#endif
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
#include "AttoSourceActorUpgradeV1.inc"
#endif
void expire_cleanup(OresSourceRootContextV1 &context);
void retire(OresSourceRootContextV1 &context, bool success) {
    bool mail_failed = false;
    std::string failed_task;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        context.retiring = true;
        context.drain_waiter = {};
        mail_main_end_locked(context, success);
        mail_failed = context.mail_failed;
        for (auto it = context.actors.rbegin(); it != context.actors.rend(); ++it) {
            auto &actor = it->second;
            if (actor.mail) {
                if (!actor.stopped) {
                    mail_force_locked(context, actor);
                    success = false;
                }
            } else if (!actor.stopped) {
                // Main may leave a request actor running, as it may any other actor. A pipeline has to end first.
                require(stop_actor_locked(context, actor));
                if (actor.descriptor_pipe)
                    success = false;
            }
        }
        if (context.pending.kind == PendingKind::task_scope) {
            context.scopes.at(context.pending.future).waiter = {};
        } else if (context.pending.kind == PendingKind::actor_spawn) {
            context.actors.at(context.pending.future).init_waiter = {};
        } else if (context.pending.kind == PendingKind::actor_request) {
            const auto request = context.requests.find(context.pending.future);
            if (request != context.requests.end())
                request->second->waiter = {};
        } else if (context.pending.kind == PendingKind::task_join) {
            const auto task = context.tasks.find(context.pending.future);
            if (task != context.tasks.end())
                task->second->waiter = {};
        }
        release_thread_waiter_locked(context, context.pending);
        release_file_waiter_locked(context, context.pending);
        discard_threads_locked(context, 0);
        if (!context.scope_stack.empty())
            success = false;
        for (auto &[id, task] : context.tasks) {
            (void)id;
            if (task->operation)
                continue;
            if (!task->completed) {
                success = false;
                if (!serves_cleanup(context, *task))
                    cancel_task_locked(context, *task);
            } else if (unheard(*task)) {
                success = false; // nobody awaited it, so it is the failure of main
                failed_task = "a task that nobody awaited failed: " + task->error->message + "\n";
            }
        }
    }
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        ores_native_actor_scheduler_control_limit(context.scheduler, now_ns() + cleanup_deadline_ns,
            [](void *raw) { expire_cleanup(*static_cast<OresSourceRootContextV1 *>(raw)); }, &context);
#endif
    oreslang_source_main_retire(&context);
    context.bytes.clear();
    context.network.retire_owner(0);
    if (context.scratch) {
        (void)ores_record_region_scratch_end();
        (void)ores_string_region_scratch_end();
        context.scratch = false;
    }
    for (auto i = context.stream_leases.begin(); i != context.stream_leases.end();) {
        if (!i->second.owner_task) {
            context.streams.at(i->second.stream).lease = 0;
            i = context.stream_leases.erase(i);
        } else
            ++i;
    }
    for (auto i = context.plans.begin(); i != context.plans.end();) {
        if (!i->second.owner_task)
            i = context.plans.erase(i);
        else
            ++i;
    }
    for (auto i = context.streams.begin(); i != context.streams.end();) {
        if (!i->second.owner_task)
            i = context.streams.erase(i);
        else
            ++i;
    }
#if ATTO_SOURCE_SQLITE
    context.statements.clear();
    context.connections.clear();
#endif
    require(ores_record_region_root_detach(context.records));
    require(ores_record_region_root_drop(context.records));
    context.records = nullptr;
    const bool healthy = ores_string_region_end() == 0;
    std::free(context.frames.data);
    context.frames = {};
    std::free(context.storage);
    context.storage = nullptr;
    if (context.retained.execution_id)
        require(ores_native_actor_scheduler_complete_retained_data(context.scheduler, context.retained));
    context.retained = {};
    const int signal = context.cancellation.load(std::memory_order_acquire);
    if (signal)
        context.exit_code = 128 + signal;
    else if (!success || !healthy) {
        if ((!context.exit_set || !failed_task.empty()) && context.stdio[2] >= 0) {
            const std::string message = !context.exit_set && context.terminal_failure
                ? "source root failed: " + context.terminal_failure->message + "\n"
                : !failed_task.empty() ? failed_task : "source root failed\n";
            size_t offset = 0;
            while (offset < message.size()) {
                const auto count = ::write(context.stdio[2], message.data() + offset, message.size() - offset);
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    break;
                offset += static_cast<size_t>(count);
            }
        }
        context.exit_code = 1;
    } else if (mail_failed)
        context.exit_code = 2;
    {
        std::lock_guard<std::mutex> lock(context.finish_mutex);
        context.done = true;
    }
    context.finished.notify_all();
}
// Nothing will read the operation a cancelled root was waiting for.
void abandon_root_pending(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &pending = context.pending;
    if (pending.kind == PendingKind::task_scope)
        context.scopes.at(pending.future).waiter = {};
    else if (pending.kind == PendingKind::actor_spawn)
        context.actors.at(pending.future).init_waiter = {};
    else if (pending.kind == PendingKind::pipe_graph)
        context.pipe_graphs.at(pending.future).waiter = {};
    else if (pending.kind == PendingKind::actor_request) {
        const auto request = context.requests.find(pending.future);
        if (request != context.requests.end()) {
            request->second->waiter = {};
            request->second->abandoned = true;
        }
        reap_abandoned_requests_locked(context);
    } else if (pending.kind == PendingKind::task_join) {
        const auto task = context.tasks.find(pending.future);
        if (task != context.tasks.end())
            task->second->waiter = {};
    } else if (pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> output_guard(context.output_mutex);
        const auto owner = context.output_owners.find(pending.fd);
        if (owner != context.output_owners.end() && owner->second == 0)
            context.output_owners.erase(owner);
    }
    release_thread_waiter_locked(context, pending);
    release_file_waiter_locked(context, pending);
    pending = {};
    serve_line_without_locked(context);
}
void guest_turn(OresSourceRootContextV1 &context, bool resume) {
    require(!active);
    active = &context;
    ores::source_bytes::Scope byte_scope(context.bytes);
    if (resume)
        attach(context);
    else {
        require(ores_string_region_begin(0) == 0);
        require(ores_record_region_root_create(&context.records));
        require(ores_record_region_root_attach(context.records));
    }
    if (root_interrupted(context))
        retire(context, false);
    else {
        const auto pc = context.pending.pc;
        if (context.unwinding.deliver)
            abandon_root_pending(context);
        ++context.guest_turns;
        if (resume)
            mail_main_wait_event(context, false);
        int64_t status = ORES_SOURCE_ROOT_FAILED;
        try {
            status = resume ? oreslang_source_main_resume(&context, pc)
                            : oreslang_source_main_init(&context);
        } catch (const std::exception &) {
            // A trusted host allocation failure cannot become a guest value.
            status = ORES_SOURCE_ROOT_FAILED;
        }
        if (status == ORES_SOURCE_ROOT_SUSPENDED && context.pending.kind != PendingKind::none &&
            !context.pending.completed) {
            ATTO_SCHEDULE_RECORD("K 0 %d %lld", static_cast<int>(context.pending.kind), schedule_object(context.pending));
            mail_main_wait_event(context, true);
            detach(context);
            arm_pending(context);
        } else if (status == ORES_SOURCE_ROOT_COMPLETED && context.pending.kind == PendingKind::none &&
                   work_left(context)) {
            // main returned. What its tasks have not finished is cancelled, and its
            // actors finish their accepted messages. Neither changes its result.
            {
                std::lock_guard<std::mutex> guard(context.mailbox_mutex);
                cancel_children_locked(context, 0);
            }
            context.pending.kind = PendingKind::mail_drain;
            detach(context);
            arm_pending(context);
        } else
            retire(context,
                   status == ORES_SOURCE_ROOT_COMPLETED && context.pending.kind == PendingKind::none);
    }
    active = nullptr;
}
void data(void *raw, size_t slot, uint64_t payload) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    const MailAnswersTold told{context};
    if (context.workers.scheduler_domain && slot == context.workers.actor_slot) {
        isolated_child_ended(context, static_cast<int64_t>(payload));
        return;
    }
    if (slot < context.mail_slots.size() && context.mail_slots[slot]) {
        mail_turn(context, *context.mail_slots[slot]);
        return;
    }
    if (slot) {
        ATTO_SCHEDULE_RECORD("M %zu", slot);
        if (payload)
            actor_turn(context, slot, payload);
        else
            actor_init_v2(context, slot);
        return;
    }
    require(payload == 0);
    guest_turn(context, false);
}
void wake(void *raw, size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    const MailAnswersTold told{context};
    require(ores_native_actor_scheduler_is_current_wake(context.scheduler, ticket));
    if (slot < context.mail_slots.size() && context.mail_slots[slot]) {
        mail_wake(context, *context.mail_slots[slot], ticket, outcome);
        return;
    }
    if (slot) {
        ATTO_SCHEDULE_RECORD("M %zu", slot);
        actor_pipe_wake(context, slot, ticket, outcome);
        return;
    }
    if (ticket.continuation_slot != 1) {
        require(ticket.continuation_slot > 2);
        task_wake(context, ticket, outcome);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(context.wake_mutex);
        context.ticket = {};
    }
    ++context.readiness_wakes;
    if (root_interrupted(context) && context.pending.kind != PendingKind::mail_drain && begin_cleanup(context, context)) {
        guest_turn(context, true);
        return;
    }
    if (const auto scope = root_interrupted(context) ? 0 : stop_due(context, nullptr)) {
        if (!ready_before_stop(context, nullptr, outcome))
            stop_body(context, nullptr, scope); // the turn gives up the wait
        guest_turn(context, true);
        return;
    }
    if (root_interrupted(context) || (outcome == ORES_NATIVE_WAKE_CANCELLED && !cleaning(context, context))) {
        require(!active);
        active = &context;
        ores::source_bytes::Scope byte_scope(context.bytes);
        attach(context);
        retire(context, false);
        active = nullptr;
        return;
    }
    if (outcome != ORES_NATIVE_WAKE_READY && !mark_readiness_failure(context, context.pending)) {
        require(!active);
        active = &context;
        ores::source_bytes::Scope byte_scope(context.bytes);
        attach(context);
        retire(context, false);
        active = nullptr;
        return;
    }
    if (complete_pending(context, context.pending)) {
        if (context.pending.kind == PendingKind::mail_drain) {
            require(!active);
            active = &context;
            ores::source_bytes::Scope byte_scope(context.bytes);
            attach(context);
            context.pending = {};
            retire(context, true);
            active = nullptr;
            return;
        }
        guest_turn(context, true);
    }
    else
        arm_pending(context);
}
// Cleanup of an ending process stops at a deadline or at a second signal. The
// root and its tasks are then dropped where they are suspended.
void expire_cleanup(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> wake_lock(context.wake_mutex);
    context.cleanup_over.store(true, std::memory_order_release);
    if (context.ticket.slot_generation && context.unwinding.cleans())
        (void)publish_wake(context, context.ticket, ORES_NATIVE_WAKE_CANCELLED);
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    for (const auto &[id, task] : context.tasks) {
        (void)id;
        if ((task->unwinding.cleans() || task->in_cleanup) && task->ticket.slot_generation)
            (void)publish_wake(context, task->ticket, ORES_NATIVE_WAKE_CANCELLED);
    }
    for (auto &[id, actor] : context.actors) {
        (void)id;
        if (actor.mail && actor.mail->life.shut())
            mail_kick_locked(context, actor); // its lane drops the frames
    }
}
void limit_cleanup(OresSourceRootContextV1 &context, const sigset_t &signals, bool root_ended, uint64_t &deadline) {
    if (context.cleanup_over.load(std::memory_order_acquire))
        return;
    const bool signalled = context.cancellation.load(std::memory_order_acquire) != 0;
    if (!signalled && !root_ended)
        return;
    if (!deadline)
        deadline = now_ns() + cleanup_deadline_ns;
    const int again = stop_request(context, signals);
    if (again && !signalled)
        context.cancellation.store(again, std::memory_order_release);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active() && !signalled && !again)
        return; // see retire: this loop runs at any moment of the virtual clock
#endif
    if (!again && now_ns() < deadline)
        return;
    expire_cleanup(context);
}
int retained_cleanup(void *, size_t, OresNativeRetainedDataTicket) {
    // The trusted process root always retires its retained DATA in its own
    // wake continuation. An asynchronous STOP is not an alternate consumer.
    return 0;
}
class Nonblocking {
    std::array<int, 3> saved_{-1, -1, -1};

  public:
    explicit Nonblocking(std::array<int, 3> &endpoints) {
        for (int fd = 0; fd < 3; ++fd) {
            saved_[fd] = fcntl(fd, F_GETFL);
            if (saved_[fd] < 0 && errno == EBADF) {
                endpoints[fd] = -1;
                continue;
            }
            if (saved_[fd] < 0 || fcntl(fd, F_SETFL, saved_[fd] | O_NONBLOCK) < 0) {
                for (int prior = 0; prior < fd; ++prior)
                    if (saved_[prior] >= 0)
                        (void)fcntl(prior, F_SETFL, saved_[prior]);
                throw std::runtime_error("stdio endpoint descriptor unavailable");
            }
            endpoints[fd] = fd;
        }
    }
    ~Nonblocking() { restore(); }
    void restore() {
        for (int fd = 0; fd < 3; ++fd)
            if (saved_[fd] >= 0)
                (void)fcntl(fd, F_SETFL, saved_[fd]);
    }
};
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// Nothing can run any more. If main has not finished, what is left waits for
// something that cannot happen.
void schedule_idle(void *raw) {
    auto &context = *static_cast<OresSourceRootContextV1 *>(raw);
    {
        std::lock_guard<std::mutex> guard(context.finish_mutex);
        if (context.done)
            return;
    }
    atto_schedule_give_up("deadlock", ATTO_SCHEDULE_EXIT_DEADLOCK);
}
#endif
// The root and the workers supervisor exist then, and nothing runs yet.
void open_vm(OresSourceRootContextV1 &context) {
    OresNativeVMConfig config{};
    OresNativeVMWakeConfig wakes{};
    OresNativeVMTaskConfig tasks{};
    for (auto &domain : config.domains) {
        domain.actor_slots = 1;
        domain.mailbox_capacity = 1;
        domain.carrier_workers = 1;
        domain.on_message = data;
        domain.context = &context;
    }
    auto &main = config.domains[ORES_NATIVE_VM_MAIN];
    main.carrier_workers = context.config.carriers;
    if (!context.descriptors.empty() || !context.descriptors_v2.empty() || !context.pipe_descriptors.empty() ||
        context.mail_program) {
        main.actor_slots = max_actor_slots + 2;
        main.mailbox_capacity = max_handles;
        main.on_failure = child_failure;
        main.on_control = actor_control_v2;
    }
    wakes.domains[ORES_NATIVE_VM_MAIN] = wake;
    tasks.on_task[ORES_NATIVE_VM_MAIN] = scheduled_task;
    tasks.on_task_cancel[ORES_NATIVE_VM_MAIN] = cancelled_task;
    context.vm = ores_native_vm_open_with_wakes_and_tasks(&config, &wakes, &tasks);
    require(context.vm);
    context.scheduler = ores_native_vm_host_scheduler(context.vm, ORES_NATIVE_VM_MAIN);
    require(context.scheduler &&
            ores_native_actor_scheduler_configure_retained_cleanup(context.scheduler, retained_cleanup));
    // The root and all its tasks may be suspended. The claimed WAKE
    // retains its credit until callback retirement, so a running continuation
    // needs one extra reservation to park again without exhausting the pool.
    require(ores_native_actor_scheduler_configure_wake_credits(
        context.scheduler, std::max<size_t>(max_tasks + 2, has_mail_actors ? mail_waits : 0)));
    require(ores_native_actor_scheduler_configure_task_slots(
        context.scheduler, std::max<size_t>(max_tasks, ORES_NATIVE_TASK_SLOTS_PER_ACTOR)));
    require(ores_native_actor_scheduler_configure_timers(
        context.scheduler, max_tasks + 1 + (has_mail_actors ? 16384 : 0)));
    require(ores_native_actor_scheduler_configure_io(context.scheduler, max_tasks + 1));
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active()) {
        ores_native_actor_scheduler_control_schedule(context.scheduler);
        atto_schedule_on_idle(schedule_idle, &context);
    }
#endif
    context.root = ores_native_actor_scheduler_spawn(context.scheduler, 0);
    require(context.root.scheduler_domain);
    context.shared_domain = context.root.scheduler_domain;
    if (main.actor_slots > 1) {
        context.workers = ores_native_vm_spawn_supervised(context.vm, ORES_NATIVE_VM_MAIN,
                                                          max_actor_slots + 1, context.root);
        require(context.workers.scheduler_domain);
    }
}
// Every actor but the workers supervisor has stopped.
void close_vm(OresSourceRootContextV1 &context) {
    require(ores_native_actor_scheduler_drain(context.scheduler));
    if (context.workers.scheduler_domain) {
        require(ores_native_vm_stop_sealed(context.vm, ORES_NATIVE_VM_MAIN, context.workers));
        require(ores_native_actor_scheduler_drain(context.scheduler));
        require(ores_native_actor_scheduler_poll_done(context.scheduler, context.workers));
        require(ores_native_vm_confirm_supervised_finalized(context.vm, ORES_NATIVE_VM_MAIN, context.workers));
        require(ores_native_vm_publish_supervised_failure(context.vm, ORES_NATIVE_VM_MAIN,
            OresNativeActorTerminalFailure{ORES_NATIVE_CONTROL_STOPPED, context.workers, 0, 0}));
        require(ores_native_actor_scheduler_drain(context.scheduler));
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        require(context.workers_terminal_delivered);
    }
    require(ores_native_actor_scheduler_pending_io_watches(context.scheduler) == 0);
    require(ores_native_actor_scheduler_pending_timers(context.scheduler) == 0);
    ores_native_vm_retire(context.vm);
    require(ores_native_vm_close(context.vm));
    context.vm = nullptr;
}
// Whether the host thread only waits for something that wakes it. It has to look
// again soon while an actor that it must account for is ending.
bool host_rests(OresSourceRootContextV1 &context) {
    if (context.cancellation.load(std::memory_order_acquire))
        return false;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    return std::none_of(context.actors.begin(), context.actors.end(), [](const auto &entry) {
        const LocalActor &actor = entry.second;
        return actor.under_workers ? !actor.terminal_published && (actor.stopped || !actor.mail) : actor.pool && actor.stopped;
    });
}
[[maybe_unused]] int run(OresSourceRootContextV1 &context) {
    auto host_poll = std::chrono::microseconds(10000);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        host_poll = std::chrono::microseconds(100); // thousands of short runs wait here
#endif
#if !defined(ATTO_APP_HOST) || !ATTO_APP_HOST
    Nonblocking endpoints(context.stdio);
#endif
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    ActorControl control(context.config.actor_control);
#endif
    sigset_t signals;
    require(sigemptyset(&signals) == 0 && sigaddset(&signals, SIGINT) == 0 &&
            sigaddset(&signals, SIGTERM) == 0);
    if (!has_app_host)
        require(::signal(SIGPIPE, SIG_IGN) != SIG_ERR && pthread_sigmask(SIG_BLOCK, &signals, nullptr) == 0);
    require(load_descriptors(context) && load_pipe_descriptors(context) && load_mail_descriptors(context));
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    ActorDeploy deploy(context);
#endif
    open_vm(context);
    require(ores_native_actor_scheduler_try_send(context.scheduler, context.root, 0) ==
                ORES_NATIVE_SEND_ACCEPTED);
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    watch_open_transfers(context);
#endif
    uint64_t cleanup_deadline = 0;
    bool rests = false; // an idle app should not wake a phone a hundred times a second
    std::unique_lock<std::mutex> lock(context.finish_mutex);
    while (!context.done) {
        context.finished.wait_for(lock, rests ? 10 * host_poll : host_poll);
        lock.unlock();
        publish_worker_notices(context);
        reap_pools(context);
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
        control.poll(context);
        deploy.poll();
        mail_expire_drains(context);
#endif
        rests = has_app_host && host_rests(context);
        lock.lock();
        const int signal = context.cancellation.load(std::memory_order_acquire) ? 0 : stop_request(context, signals);
        if (signal) {
            context.cancellation.store(signal, std::memory_order_release);
            std::lock_guard<std::mutex> wake_lock(context.wake_mutex);
            if (context.ticket.slot_generation && !cleaning(context, context))
                (void)publish_wake(context, context.ticket, ORES_NATIVE_WAKE_CANCELLED);
        }
        limit_cleanup(context, signals, false, cleanup_deadline);
    }
    lock.unlock();
    // A root guest can retire before cancelled descendants finish their
    // physical cleanup. Scheduler drain only covers runnable work, not
    // transferred wake/timer credits. Keep the VM alive through every
    // authenticated child terminal receipt, including a parked scope join.
    for (;;) {
        publish_worker_notices(context);
        reap_pools(context);
        bool settled = true;
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            for (const auto &[id, task] : context.tasks) {
                (void)id;
                if (!task->completed && !task->operation) {
                    settled = false;
                    break;
                }
            }
            if (settled) {
                for (const auto &[id, actor] : context.actors) {
                    (void)id;
                    if (!actor_finished(context, actor)
                            || (actor.under_workers && !actor.terminal_delivered)) {
                        settled = false;
                        break;
                    }
                }
            }
        }
        if (settled)
            break;
        limit_cleanup(context, signals, true, cleanup_deadline);
        std::unique_lock<std::mutex> retirement_lock(context.finish_mutex);
        context.finished.wait_for(retirement_lock, host_poll);
    }
    reap_pools(context);
    require(context.pools.empty());
    // No task is left that could start another thread.
    const bool threads_ended = await_threads(context, signals);
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
    close_files(context);
#endif
    mail_report_unhandled(context);
    close_vm(context);
    write_workers_receipt(context);
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    write_actor_events(context);
#endif
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    if (!context.exit_code && !context.cancellation.load(std::memory_order_acquire))
        deploy.started();
#endif
#if !defined(ATTO_APP_HOST) || !ATTO_APP_HOST
    if (!threads_ended) {
        // The process was told to stop while threads still run. They use the
        // context, so nothing may be destroyed: leave all of it to the system.
        endpoints.restore();
        _exit(context.exit_code);
    }
#else
    require(threads_ended);
#endif
    return context.exit_code;
}
} // namespace

extern "C" int32_t ores_source_root_storage(OresSourceRootContextV1 *ctx, uint64_t bytes, uint64_t alignment,
                                            void **out) {
    auto *context = current(true);
    if (!context || context != ctx || !out || !bytes || bytes > 64u * 1024 * 1024 ||
        alignment < sizeof(void *) || alignment > 4096 || (alignment & (alignment - 1)))
        return ORES_SOURCE_OP_DENIED;
    if (!context->storage) {
        if (context->retiring || posix_memalign(&context->storage, alignment, bytes))
            return ORES_SOURCE_OP_DENIED;
        std::memset(context->storage, 0, bytes);
        context->storage_size = bytes;
        context->storage_alignment = alignment;
    }
    if (bytes != context->storage_size || alignment != context->storage_alignment)
        return ORES_SOURCE_OP_DENIED;
    *out = context->storage;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_root_set_exit_code(int64_t code) {
    auto *ctx = current();
    if (!ctx || ctx->exit_set || ctx->pending.kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    ctx->exit_code = static_cast<int>(static_cast<uint64_t>(code) & UINT64_C(255));
    ctx->exit_set = true;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_root_scratch_begin(OresSourceRootContextV1 *ctx) {
    auto *context = current();
    if (!context || context != ctx || context->scratch)
        return ORES_SOURCE_OP_DENIED;
    if (!ores_record_region_scratch_begin_exclusive())
        return ORES_SOURCE_OP_DENIED;
    if (!ores_string_region_scratch_begin()) {
        (void)ores_record_region_scratch_end();
        return ORES_SOURCE_OP_DENIED;
    }
    context->scratch = true;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_root_scratch_end(OresSourceRootContextV1 *ctx) {
    auto *context = current(true);
    if (!context || context != ctx || !context->scratch)
        return ORES_SOURCE_OP_DENIED;
    const bool record_ok = ores_record_region_scratch_end() != 0;
    const bool text_ok = ores_string_region_scratch_end() != 0;
    context->scratch = false;
    return record_ok && text_ok ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
namespace {
struct IoCaller {
    OresSourceRootContextV1 *root = nullptr;
    int64_t task = 0;
    Pending *pending = nullptr;
    explicit operator bool() const { return root != nullptr; }
};
IoCaller io_caller(bool retirement = false, bool mail_frames = false) {
    if (auto *root = current(retirement))
        return {root, 0, &root->pending};
    if (active_task && (active_task->home ? mail_frames : task_may_operate(*active_task) || retirement) &&
        task_on_lane(*active_task))
        return {active_task->owner, active_task->id, &active_task->pending};
    return {};
}
// Caller holds the root mailbox lock while resolving or granting a typed endpoint.
LocalChannel *owned_channel(const IoCaller &caller, int64_t channel) {
    if (!caller || (caller.task && !active_task->channel_authority.count(channel)))
        return nullptr;
    const auto found = caller.root->channels.find(channel);
    return found == caller.root->channels.end() ? nullptr : &found->second;
}
bool transfer_channel(const void *raw, int64_t handle, const OresSourceValueLayoutV2 &layout, bool importing) {
    const auto &caller = *static_cast<const IoCaller *>(raw);
    const auto found = caller.root->channels.find(handle);
    if (found == caller.root->channels.end() || !ores::source_transfer::same_layout(found->second.layout, layout)) {
        return false;
    }
    if (!importing)
        return owned_channel(caller, handle) && (found->second.shared = true);
    if (caller.task)
        active_task->channel_authority.insert(handle);
    else
        found->second.main_holds = true;
    return true;
}
} // namespace
static void move_to_scope_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task, int64_t to);
namespace {
#include "AttoSourceFuturesV1.inc"
ores::source_transfer::CapabilityAccess channel_transfer_access(const IoCaller &caller) {
    return {&caller, transfer_channel, [](const void *raw, int64_t handle, bool importing) {
                return transfer_future(*static_cast<const IoCaller *>(raw), handle, importing);
            }};
}
bool owns_stream(const IoCaller &caller, int64_t stream) {
    const auto found = caller.root->streams.find(stream);
    return found != caller.root->streams.end() && found->second.owner_task == caller.task;
}
bool owns_plan(const IoCaller &caller, int64_t plan) {
    const auto found = caller.root->plans.find(plan);
    return found != caller.root->plans.end() && found->second.owner_task == caller.task;
}
} // namespace
namespace {
Pending *start_network(const IoCaller &caller, PendingKind kind, int64_t pc) {
    if (!caller || pc <= 0 || caller.pending->kind != PendingKind::none)
        return nullptr;
    auto *pending = caller.pending;
    pending->kind = kind;
    pending->pc = pc;
    pending->owner_task = caller.task;
    return pending;
}
int32_t net_ready(const IoCaller &caller, Pending &pending) {
    return complete_pending(*caller.root, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
int32_t net_value_result(PendingKind kind, int64_t *out, OresSourceErrorV1 *error) {
    const auto caller = io_caller(false, kind == PendingKind::sleep);
    if (!caller || !out || !error || caller.pending->kind != kind || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &pending = *caller.pending;
    if (pending.write_error) {
        const auto status = failure(*pending.write_error, error);
        pending = {};
        return status;
    }
    *out = pending.net_result;
    pending = {};
    return ORES_SOURCE_OP_OK;
}
int32_t net_void_result(PendingKind kind, OresSourceErrorV1 *error) {
    int64_t ignored = 0;
    return net_value_result(kind, &ignored, error);
}
} // namespace
extern "C" int32_t ores_source_cli_net_listen(int64_t host, int64_t port, int64_t pc) {
    const auto caller = io_caller();
    const auto text = string_value(host);
    if (!text)
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_listen, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    ores::source_tcp::Error error;
    const auto handle = caller.root->new_handle();
    if (caller.root->network.listen(handle, caller.task, *text, port, error))
        pending->net_result = handle;
    else
        pending->write_error = Failure{error.code, std::move(error.message)};
    pending->completed = true;
    return ORES_SOURCE_AWAIT_READY;
}
extern "C" int32_t ores_source_cli_net_listen_result(int64_t *out, OresSourceErrorV1 *error) {
    return net_value_result(PendingKind::net_listen, out, error);
}
extern "C" int32_t ores_source_cli_net_accept(int64_t listener, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || caller.root->network.descriptor(listener, caller.task) < 0)
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_accept, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->net_handle = listener;
    pending->net_result = caller.root->new_handle();
    return net_ready(caller, *pending);
}
extern "C" int32_t ores_source_cli_net_accept_result(int64_t *out, OresSourceErrorV1 *error) {
    return net_value_result(PendingKind::net_accept, out, error);
}
extern "C" int32_t ores_source_cli_net_local_port(int64_t listener, int64_t pc) {
    const auto caller = io_caller();
    int64_t port = 0;
    if (!caller || !caller.root->network.port(listener, caller.task, port))
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_port, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->net_result = port;
    pending->completed = true;
    return ORES_SOURCE_AWAIT_READY;
}
extern "C" int32_t ores_source_cli_net_local_port_result(int64_t *out, OresSourceErrorV1 *error) {
    return net_value_result(PendingKind::net_port, out, error);
}
extern "C" int32_t ores_source_cli_net_split(int64_t connection, int64_t *reader, int64_t *writer,
                                             OresSourceErrorV1 *out_error) {
    const auto caller = io_caller();
    if (!caller || !reader || !writer || !out_error ||
        !caller.root->network.can_move(connection, caller.task, ores::source_tcp::Kind::connection))
        return ORES_SOURCE_OP_DENIED;
    const auto a = caller.root->new_handle(), b = caller.root->new_handle();
    ores::source_tcp::Error error;
    if (!caller.root->network.split(connection, caller.task, a, b, error))
        return failure({error.code, error.message}, out_error);
    *reader = a;
    *writer = b;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_net_read(int64_t reader, int64_t max, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || caller.root->network.descriptor(reader, caller.task) < 0)
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_read, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->net_handle = reader;
    if (max <= 0 || static_cast<uint64_t>(max) > ores::source_bytes::max_value_bytes) {
        pending->write_error = io_failure(EINVAL, "TCP read bound");
        pending->completed = true;
        return ORES_SOURCE_AWAIT_READY;
    }
    pending->max_read_bytes = static_cast<size_t>(max);
    return net_ready(caller, *pending);
}
extern "C" int32_t ores_source_cli_net_read_result(int64_t *out, OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !out || !error || caller.pending->kind != PendingKind::net_read || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &pending = *caller.pending;
    if (pending.write_error)
        return net_value_result(PendingKind::net_read, out, error);
    auto *owner = ores::source_bytes::current();
    if (!owner || !owner->insert(pending.network_bytes, *out))
        return ORES_SOURCE_OP_DENIED;
    pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_net_write(int64_t writer, int64_t bytes, int64_t pc) {
    const auto caller = io_caller();
    auto *owner = ores::source_bytes::current();
    if (!caller || !owner || caller.root->network.descriptor(writer, caller.task) < 0)
        return ORES_SOURCE_AWAIT_DENIED;
    const auto payload = owner->view(bytes);
    if (!payload)
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_write, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->net_handle = writer;
    pending->network_bytes = payload;
    if (!owner->close(bytes)) {
        *pending = {};
        return ORES_SOURCE_AWAIT_DENIED;
    }
    return net_ready(caller, *pending);
}
extern "C" int32_t ores_source_cli_net_write_result(OresSourceErrorV1 *error) {
    return net_void_result(PendingKind::net_write, error);
}
extern "C" int32_t ores_source_cli_net_close(int64_t capability, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || caller.root->network.descriptor(capability, caller.task) < 0)
        return ORES_SOURCE_AWAIT_DENIED;
    auto *pending = start_network(caller, PendingKind::net_close, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    if (!caller.root->network.close(capability, caller.task))
        pending->write_error = io_failure(EBADF, "TCP close authority");
    pending->completed = true;
    return ORES_SOURCE_AWAIT_READY;
}
extern "C" int32_t ores_source_cli_net_close_result(OresSourceErrorV1 *error) {
    return net_void_result(PendingKind::net_close, error);
}
extern "C" int32_t ores_source_cli_sleep(int64_t ms, int64_t pc) {
    const auto caller = io_caller(false, true);
    auto *pending = start_network(caller, PendingKind::sleep, pc);
    if (!pending)
        return ORES_SOURCE_AWAIT_DENIED;
    if (ms < 0 || ms > 86400000) {
        pending->write_error = io_failure(EINVAL, "sleep duration");
        pending->completed = true;
        return ORES_SOURCE_AWAIT_READY;
    }
    pending->deadline = now_ns() + static_cast<uint64_t>(ms) * 1000000;
    // Also a sleep of zero ends this turn. A loop of them would otherwise keep its carrier for good.
    return ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_sleep_result(OresSourceErrorV1 *error) {
    return net_void_result(PendingKind::sleep, error);
}
extern "C" int32_t ores_source_cli_take_operation_failure(OresSourceErrorV1 *out) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || !out)
        return -1;
    // A stage may trap an ordinary source exception, but cannot access
    // its root or task's operation-failure sidecar.
    if (caller_id < 0)
        return 0;
    auto &failure = caller_id ? active_task->operation_failure : context->terminal_failure;
    if (!failure)
        return 0;
    if (!publish_failure(*failure, *out))
        return -1;
    failure.reset();
    return 1;
}
namespace {
FrameStack *active_frames(MailActor **mail) {
    if (active_task) {
        *mail = active_task->home ? active_task->home->mail.get() : nullptr;
        return &active_task->frames;
    }
    auto *root = current();
    return root ? &root->frames : nullptr;
}
} // namespace
// class_name is a text, or zero for plain Error.
extern "C" int32_t ores_source_root_uncaught_error(int64_t error, int64_t class_name) {
    auto *root = current();
    auto failure = root ? guest_failure(error) : std::nullopt;
    if (!failure)
        return ORES_SOURCE_OP_DENIED;
    if (class_name) {
        auto name = string_value(class_name);
        if (!name)
            return ORES_SOURCE_OP_DENIED;
        failure->message = failure->message.empty() ? std::move(*name) : *name + ": " + failure->message;
    }
    root->terminal_failure = std::move(failure);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_frame_push(int64_t bytes, int64_t *out) {
    MailActor *mail = nullptr;
    auto *frames = active_frames(&mail);
    if (!frames || !out || bytes <= 0 || static_cast<size_t>(bytes) > max_frame_stack - frames->used)
        return ORES_SOURCE_OP_DENIED;
    const auto needed = frames->used + static_cast<size_t>(bytes);
    if (needed > frames->capacity) {
        const auto capacity = std::max<size_t>(needed, std::max<size_t>(frames->capacity * 2, 1024));
        uint32_t block = 0;
        auto *data = static_cast<char *>(mail ? mail_storage(*active_task->home, capacity, 16, block) : std::malloc(capacity));
        if (!data)
            return ORES_SOURCE_OP_DENIED;
        if (frames->used)
            std::memcpy(data, frames->data, frames->used);
        if (frames->data && mail)
            mail->memory->release_frame(frames->block);
        else
            std::free(frames->data);
        frames->data = data;
        frames->block = block;
        frames->capacity = capacity;
    }
    *out = reinterpret_cast<int64_t>(frames->data + frames->used);
    frames->used = needed;
    return ORES_SOURCE_OP_OK;
}
// The popped bytes stay readable until the next push.
extern "C" int32_t ores_source_cli_frame_pop(int64_t bytes, int64_t *out) {
    MailActor *mail = nullptr;
    auto *frames = active_frames(&mail);
    if (!frames || !out || bytes <= 0 || static_cast<size_t>(bytes) > frames->used)
        return ORES_SOURCE_OP_DENIED;
    frames->used -= static_cast<size_t>(bytes);
    *out = reinterpret_cast<int64_t>(frames->data + frames->used);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_args_count(int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out)
        return ORES_SOURCE_OP_DENIED;
    *out = static_cast<int64_t>(ctx->config.arguments.size());
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_arg(int64_t index, int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out || index < 0 || static_cast<uint64_t>(index) >= ctx->config.arguments.size())
        return ORES_SOURCE_OP_DENIED;
    auto value = publish_string(ctx->config.arguments[static_cast<size_t>(index)]);
    if (!value)
        return ORES_SOURCE_OP_DENIED;
    *out = value;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_stdin(int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out)
        return ORES_SOURCE_OP_DENIED;
    if (!ctx->stdin_handle) {
        ctx->stdin_handle = ctx->new_handle();
        Stream stream;
        stream.owner_task = caller.task;
        stream.stdin_stream = true;
        stream.process_fd = ctx->stdio[0];
        ctx->streams.emplace(ctx->stdin_handle, std::move(stream));
    }
    if (!owns_stream(caller, ctx->stdin_handle))
        return ORES_SOURCE_OP_DENIED;
    *out = ctx->stdin_handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_tail_open(int64_t path, int64_t window, int64_t *out,
                                             OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out || !error)
        return ORES_SOURCE_OP_DENIED;
    if (window < 1 || window > 10000 || ctx->streams.size() >= max_handles)
        return failure(io_failure(error_limit, "tail window or resource limit"), error);
    Failure reason;
    auto granted = authorized_path(*ctx, path, reason);
    if (!granted)
        return failure(reason, error);
    Stream stream;
    stream.owner_task = caller.task;
    stream.path = *granted;
    stream.file = open_regular(stream.path, stream.identity, reason);
    if (!stream.file || !seed_tail(stream, static_cast<size_t>(window), reason))
        return failure(reason, error);
    const auto handle = ctx->new_handle();
    ctx->streams.emplace(handle, std::move(stream));
    *out = handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_tail_initial_count(int64_t tail, int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out)
        return ORES_SOURCE_OP_DENIED;
    auto i = ctx->streams.find(tail);
    if (i == ctx->streams.end() || i->second.owner_task != caller.task || i->second.stdin_stream || i->second.initial_released)
        return ORES_SOURCE_OP_DENIED;
    *out = static_cast<int64_t>(i->second.initial.size());
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_tail_initial_at(int64_t tail, int64_t index, int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out || index < 0)
        return ORES_SOURCE_OP_DENIED;
    auto i = ctx->streams.find(tail);
    if (i == ctx->streams.end() || i->second.owner_task != caller.task || i->second.stdin_stream || i->second.initial_released ||
        static_cast<uint64_t>(index) >= i->second.initial.size())
        return ORES_SOURCE_OP_DENIED;
    auto value = publish_string(i->second.initial[static_cast<size_t>(index)]);
    if (!value)
        return ORES_SOURCE_OP_DENIED;
    *out = value;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_tail_initial_release(int64_t tail) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx)
        return ORES_SOURCE_OP_DENIED;
    auto i = ctx->streams.find(tail);
    if (i == ctx->streams.end() || i->second.owner_task != caller.task || i->second.stdin_stream || i->second.initial_released)
        return ORES_SOURCE_OP_DENIED;
    std::vector<std::string>().swap(i->second.initial);
    i->second.initial_released = true;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_tail_close(int64_t tail, OresSourceErrorV1 *error) {
    const auto caller = io_caller(true);
    auto *ctx = caller.root;
    if (!ctx || !error)
        return ORES_SOURCE_OP_DENIED;
    auto i = ctx->streams.find(tail);
    if (i == ctx->streams.end() || i->second.owner_task != caller.task || i->second.stdin_stream || i->second.lease)
        return ORES_SOURCE_OP_DENIED;
    for (const auto &plan : ctx->plans)
        if (std::find(plan.second.streams.begin(), plan.second.streams.end(), tail) !=
            plan.second.streams.end())
            return ORES_SOURCE_OP_DENIED;
    ctx->streams.erase(i);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_select_plan(const int64_t *streams, uint64_t count, int64_t *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !streams || !out || !count || count > 32 || ctx->plans.size() >= max_handles)
        return ORES_SOURCE_OP_DENIED;
    std::set<int64_t> unique;
    for (uint64_t i = 0; i < count; ++i) {
        auto stream = ctx->streams.find(streams[i]);
        if (stream == ctx->streams.end() || stream->second.owner_task != caller.task || stream->second.lease ||
            (!stream->second.stdin_stream && !stream->second.initial_released) ||
            !unique.insert(streams[i]).second)
            return ORES_SOURCE_OP_DENIED;
    }
    const auto handle = ctx->new_handle();
    ctx->plans.emplace(handle, Plan{{streams, streams + count}, 0, caller.task});
    *out = handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_select_plan_close(int64_t plan) {
    const auto caller = io_caller(true);
    auto *ctx = caller.root;
    if (!ctx || !owns_plan(caller, plan) || (caller.pending->plan == plan && caller.pending->kind == PendingKind::read))
        return ORES_SOURCE_OP_DENIED;
    return ctx->plans.erase(plan) == 1 ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t ores_source_cli_read_line(int64_t stream, int64_t pc) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !owns_stream(caller, stream) || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    const auto &endpoint = ctx->streams.at(stream);
    if (endpoint.lease || (!endpoint.stdin_stream && !endpoint.initial_released))
        return ORES_SOURCE_AWAIT_DENIED;
    caller.pending->kind = PendingKind::read;
    caller.pending->owner_task = caller.task;
    caller.pending->stream = stream;
    caller.pending->pc = pc;
    return complete_pending(*ctx, *caller.pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_select_line(int64_t plan, int64_t pc) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !owns_plan(caller, plan) || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    caller.pending->kind = PendingKind::read;
    caller.pending->owner_task = caller.task;
    caller.pending->plan = plan;
    caller.pending->pc = pc;
    return complete_pending(*ctx, *caller.pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_select_once(const int64_t *streams, uint64_t count, int64_t cursor,
                                               int64_t pc) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !streams || !count || count > 32 || cursor < 0 || pc <= 0 ||
        caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::set<int64_t> unique;
    for (uint64_t i = 0; i < count; ++i) {
        auto stream = ctx->streams.find(streams[i]);
        if (stream == ctx->streams.end() || stream->second.owner_task != caller.task || stream->second.lease ||
            (!stream->second.stdin_stream && !stream->second.initial_released) ||
            !unique.insert(streams[i]).second)
            return ORES_SOURCE_AWAIT_DENIED;
    }
    caller.pending->kind = PendingKind::read;
    caller.pending->owner_task = caller.task;
    caller.pending->inline_streams.assign(streams, streams + count);
    caller.pending->inline_cursor = static_cast<size_t>(static_cast<uint64_t>(cursor) % count);
    caller.pending->pc = pc;
    return complete_pending(*ctx, *caller.pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_line_result(OresSourceLineReceiptV1 *out) {
    const auto caller = io_caller();
    auto *ctx = caller.root;
    if (!ctx || !out || caller.pending->kind != PendingKind::read || !caller.pending->completed ||
        !caller.pending->line)
        return ORES_SOURCE_OP_DENIED;
    auto &line = *caller.pending->line;
    OresSourceLineReceiptV1 value{};
    value.ordinal = static_cast<int64_t>(line.ordinal);
    value.kind = line.kind;
    if (line.kind == ORES_SOURCE_LINE_VALUE) {
        value.text = publish_string(line.text);
        if (!value.text)
            return ORES_SOURCE_OP_DENIED;
    } else if (line.kind == ORES_SOURCE_LINE_ERROR && !publish_failure(line.error, value.error))
        return ORES_SOURCE_OP_DENIED;
    *out = value;
    *caller.pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_write(int64_t channel, int64_t text, int64_t newline, int64_t pc) {
    const auto caller = io_caller(false, true);
    auto *ctx = caller.root;
    if (!ctx || channel < 1 || channel > 3 || (newline != 0 && newline != 1) || pc <= 0 ||
        caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto string = string_value(text);
    if (!string || string->size() > max_output_record)
        return ORES_SOURCE_AWAIT_DENIED;
    caller.pending->kind = PendingKind::write;
    caller.pending->owner_task = caller.task;
    caller.pending->pc = pc;
    caller.pending->fd = channel == 1 ? ctx->stdio[1] : ctx->stdio[2];
    caller.pending->output = std::move(*string);
    if (newline)
        caller.pending->output += '\n';
    caller.pending->deadline = now_ns() + output_deadline_ns;
    if (active_task && active_task->home && active_task->home->mail->hidden) {
        caller.pending->completed = true; // and nobody sees it
        return ORES_SOURCE_AWAIT_READY;
    }
    return complete_pending(*ctx, *caller.pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_write_result(OresSourceErrorV1 *error) {
    const auto caller = io_caller(false, true);
    auto *ctx = caller.root;
    if (!ctx || !error || caller.pending->kind != PendingKind::write || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    const int32_t result =
        caller.pending->write_error ? failure(*caller.pending->write_error, error) : ORES_SOURCE_OP_OK;
    *caller.pending = {};
    return result;
}

#if ATTO_SOURCE_SQLITE
namespace {
Failure db_failure(sqlite3 *db, int code, std::string_view operation) {
    const char *message = db ? sqlite3_errmsg(db) : sqlite3_errstr(code);
    return {code, std::string(operation) + ": " + (message ? message : "SQLite error")};
}
int readonly_query(void *, int operation, const char *, const char *second, const char *, const char *) {
    switch (operation) {
    case SQLITE_SELECT:
    case SQLITE_READ:
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_FUNCTION: {
        if (!second)
            return SQLITE_DENY;
        const std::string_view name(second);
        if (name == "load_extension" || name == "readfile" || name == "writefile" || name == "fts3_tokenizer")
            return SQLITE_DENY;
        return SQLITE_OK;
    }
    default:
        return SQLITE_DENY;
    }
}
int query_progress(void *raw) {
    auto &db = *static_cast<Database *>(raw);
    const bool cleanup = active_task ? cleaning(*active_task->owner, *active_task) : active && cleaning(*active, *active);
    return (!cleanup && db.cancellation && db.cancellation->load(std::memory_order_acquire)) ||
           (db.deadline && now_ns() >= db.deadline);
}
constexpr uint64_t query_deadline_ns = 1000000000ull;
struct DatabaseAuthority {
    OresSourceRootContextV1 *root;
    std::map<int64_t, std::unique_ptr<Database>> *connections;
    std::map<int64_t, std::unique_ptr<Statement>> *statements;
};
std::optional<DatabaseAuthority> current_database(bool retirement = false) {
    if (auto *root = current(retirement))
        return DatabaseAuthority{root, &root->connections, &root->statements};
    if (active_task && (task_may_operate(*active_task) || retirement) &&
        ores_native_actor_scheduler_is_current_actor(active_task->owner->scheduler, active_task->owner->root))
        return DatabaseAuthority{active_task->owner, &active_task->connections, &active_task->statements};
    if (active_actor && (active_actor->actor->descriptor_v2 || active_actor->actor->descriptor_pipe) &&
        ores_native_actor_scheduler_is_current_actor(active_actor->owner->scheduler, active_actor->actor->ref))
        return DatabaseAuthority{active_actor->owner, &active_actor->actor->connections, &active_actor->actor->statements};
    return std::nullopt;
}
} // namespace
extern "C" int32_t ores_source_cli_sqlite_open_readonly(int64_t path, int64_t *out,
                                                        OresSourceErrorV1 *error) {
    auto ctx = current_database();
    if (!ctx || !out || !error)
        return ORES_SOURCE_OP_DENIED;
    if (ctx->connections->size() >= max_handles)
        return failure(db_failure(nullptr, SQLITE_FULL, "SQLite connection quota"), error);
    Failure denied;
    auto granted = authorized_path(*ctx->root, path, denied);
    if (!granted)
        return failure(denied, error);
    struct stat before{}, after{};
    auto admitted = open_regular(*granted, before, denied);
    if (!admitted)
        return failure(denied, error);
    auto connection = std::make_unique<Database>();
    int flags = SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    const int status = sqlite3_open_v2(granted->c_str(), &connection->connection, flags, nullptr);
    if (status != SQLITE_OK)
        return failure(db_failure(connection->connection, status, "open read-only database"), error);
    auto verified = open_regular(*granted, after, denied);
    if (!verified || !same_file(before, after) || sqlite3_db_readonly(connection->connection, "main") != 1)
        return failure(io_failure(EACCES, "database path or read-only capability changed"), error);
    sqlite3_extended_result_codes(connection->connection, 1);
    sqlite3_busy_timeout(connection->connection, 0);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_LENGTH, 1024 * 1024);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_SQL_LENGTH, 65536);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_COLUMN, 128);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_VARIABLE_NUMBER, 128);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_ATTACHED, 0);
    sqlite3_limit(connection->connection, SQLITE_LIMIT_VDBE_OP, 100000);
#ifdef SQLITE_DBCONFIG_DEFENSIVE
    if (sqlite3_db_config(connection->connection, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
        return failure(db_failure(connection->connection, SQLITE_ERROR, "configure SQLite defensive mode"),
                       error);
#endif
#ifdef SQLITE_DBCONFIG_TRUSTED_SCHEMA
    if (sqlite3_db_config(connection->connection, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK)
        return failure(db_failure(connection->connection, SQLITE_ERROR, "configure SQLite schema trust"),
                       error);
#endif
    if (sqlite3_set_authorizer(connection->connection, readonly_query, nullptr) != SQLITE_OK)
        return failure(db_failure(connection->connection, SQLITE_ERROR, "configure SQLite read authority"),
                       error);
    connection->cancellation = &ctx->root->cancellation;
    sqlite3_progress_handler(connection->connection, 1000, query_progress, connection.get());
    const auto handle = ctx->root->new_handle();
    ctx->connections->emplace(handle, std::move(connection));
    *out = handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_prepare(int64_t connection, int64_t sql, int64_t *out,
                                                  OresSourceErrorV1 *error) {
    auto ctx = current_database();
    if (!ctx || !out || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->connections->find(connection);
    if (found == ctx->connections->end())
        return ORES_SOURCE_OP_DENIED;
    auto text = string_value(sql);
    if (!text)
        return ORES_SOURCE_OP_DENIED;
    auto &db = *found->second;
    if (text->empty() || text->size() > max_line || text->find('\0') != std::string::npos ||
        ctx->statements->size() >= max_handles)
        return failure(db_failure(nullptr, SQLITE_TOOBIG, "SQLite statement bounds"), error);
    auto stmt = std::make_unique<Statement>();
    const char *tail = nullptr;
    db.deadline = now_ns() + query_deadline_ns;
    const int status = sqlite3_prepare_v2(db.connection, text->data(), static_cast<int>(text->size()),
                                          &stmt->statement, &tail);
    db.deadline = 0;
    if (status != SQLITE_OK)
        return failure(db_failure(db.connection, status, "prepare read-only statement"), error);
    if (!stmt->statement || !tail || !sqlite3_stmt_readonly(stmt->statement) ||
        std::any_of(tail, static_cast<const char *>(text->data()) + text->size(),
                    [](char ch) { return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n'; }))
        return failure(db_failure(nullptr, SQLITE_AUTH, "expected one read-only SQL statement"), error);
    const auto handle = ctx->root->new_handle();
    stmt->connection = connection;
    ctx->statements->emplace(handle, std::move(stmt));
    *out = handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_bind_text(int64_t statement, int64_t index, int64_t value,
                                                    OresSourceErrorV1 *error) {
    auto ctx = current_database();
    if (!ctx || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->statements->find(statement);
    if (found == ctx->statements->end())
        return ORES_SOURCE_OP_DENIED;
    auto &slot = *found->second;
    if (slot.row || slot.done)
        return ORES_SOURCE_OP_DENIED;
    auto text = string_value(value);
    if (!text)
        return ORES_SOURCE_OP_DENIED;
    if (index <= 0 || index > sqlite3_bind_parameter_count(slot.statement) || text->size() > max_line)
        return failure(db_failure(nullptr, SQLITE_RANGE, "SQLite text binding bounds"), error);
    const auto status = sqlite3_bind_text(slot.statement, static_cast<int>(index), text->data(),
                                          static_cast<int>(text->size()), SQLITE_TRANSIENT);
    if (status != SQLITE_OK)
        return failure(db_failure(sqlite3_db_handle(slot.statement), status, "SQLite text binding"), error);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_step(int64_t statement, int64_t *row, OresSourceErrorV1 *error) {
    auto ctx = current_database();
    if (!ctx || !row || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->statements->find(statement);
    if (found == ctx->statements->end())
        return ORES_SOURCE_OP_DENIED;
    auto &slot = *found->second;
    if (slot.done)
        return ORES_SOURCE_OP_DENIED;
    auto &db = *ctx->connections->at(slot.connection);
    db.deadline = now_ns() + query_deadline_ns;
    const auto status = sqlite3_step(slot.statement);
    db.deadline = 0;
    slot.row = status == SQLITE_ROW;
    slot.done = status != SQLITE_ROW;
    if (status != SQLITE_ROW && status != SQLITE_DONE)
        return failure(db_failure(db.connection, status, "SQLite step failed"), error);
    *row = slot.row ? 1 : 0;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_column_text(int64_t statement, int64_t index, int64_t *out,
                                                      OresSourceErrorV1 *error) {
    auto ctx = current_database();
    if (!ctx || !out || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->statements->find(statement);
    if (found == ctx->statements->end())
        return ORES_SOURCE_OP_DENIED;
    auto &slot = *found->second;
    if (!slot.row || index < 0 || index >= sqlite3_column_count(slot.statement))
        return ORES_SOURCE_OP_DENIED;
    const auto column = static_cast<int>(index);
    if (sqlite3_column_type(slot.statement, column) != SQLITE_TEXT)
        return failure(db_failure(nullptr, SQLITE_MISMATCH, "SQLite column is not text"), error);
    const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(slot.statement, column));
    const int size = sqlite3_column_bytes(slot.statement, column);
    if (size < 0 || static_cast<size_t>(size) > max_line)
        return failure(db_failure(nullptr, SQLITE_TOOBIG, "SQLite text field exceeds limit"), error);
    if (!text && size)
        return failure(db_failure(nullptr, SQLITE_NOMEM, "SQLite text field allocation"), error);
    const std::string_view value(text ? text : "", static_cast<size_t>(size));
    if (!valid_text(value))
        return failure(db_failure(nullptr, SQLITE_MISMATCH, "SQLite text field is invalid UTF-8"), error);
    const auto handle = publish_string(value);
    if (!handle)
        return ORES_SOURCE_OP_DENIED;
    *out = handle;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_statement_close(int64_t statement, OresSourceErrorV1 *error) {
    auto ctx = current_database(true);
    if (!ctx || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->statements->find(statement);
    if (found == ctx->statements->end())
        return ORES_SOURCE_OP_DENIED;
    auto &slot = *found->second;
    auto *db = sqlite3_db_handle(slot.statement);
    const auto status = sqlite3_finalize(std::exchange(slot.statement, nullptr));
    ctx->statements->erase(found);
    if (status != SQLITE_OK)
        return failure(db_failure(db, status, "SQLite statement close"), error);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_sqlite_connection_close(int64_t connection, OresSourceErrorV1 *error) {
    auto ctx = current_database(true);
    if (!ctx || !error)
        return ORES_SOURCE_OP_DENIED;
    auto found = ctx->connections->find(connection);
    if (found == ctx->connections->end())
        return ORES_SOURCE_OP_DENIED;
    for (const auto &stmt : *ctx->statements)
        if (stmt.second->connection == connection)
            return ORES_SOURCE_OP_DENIED;
    auto &value = *found->second;
    const auto status = sqlite3_close(value.connection);
    if (status != SQLITE_OK)
        return failure(db_failure(value.connection, status, "SQLite connection close"), error);
    value.connection = nullptr;
    ctx->connections->erase(found);
    return ORES_SOURCE_OP_OK;
}
#endif
#if defined(ATTO_SOURCE_ENV) && ATTO_SOURCE_ENV
#include "AttoSourceEnvV1.inc"
#endif
#if defined(ATTO_SAVED_ACTOR_HOST) && ATTO_SAVED_ACTOR_HOST
#include "AttoSavedActorsV1.inc"
#elif defined(ATTO_APP_HOST) && ATTO_APP_HOST
#include "AttoAppHostV1.inc"
#else
int main(int argc, char **argv) {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    // Each run is a fork of this process, made before it has any thread.
    std::vector<char *> served;
    if (argc > 2 && std::string_view(argv[1]) == "--schedule-serve") {
        atto_schedule_serve(argv[2]);
        served = {argv[0]};
        served.insert(served.end(), argv + 3, argv + argc);
        argc = static_cast<int>(served.size());
        served.push_back(nullptr);
        argv = served.data();
    }
#endif
    try {
        OresSourceRootContextV1 context(options(argc, argv));
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
        open_files(context);
#endif
#if defined(ATTO_SOURCE_ENV) && ATTO_SOURCE_ENV
        open_environment(context.config.env);
#endif
        return run(context);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "Atto native source launcher: %s\n", error.what());
        return 1;
    }
}
#endif
// Looks for the slot of an ended actor. False if one may come free in a moment.
static bool free_slot_locked(OresSourceRootContextV1 &context) {
    bool returning = false;
    for (auto left = context.ended_slots.size(); left && context.free_slots.empty(); --left) {
        const auto ref = context.ended_slots.front();
        context.ended_slots.pop_front();
        const int reclaimed = reclaim_slot_locked(context, ref);
        if (reclaimed <= 0) {
            returning = returning || reclaimed < 0;
            context.ended_slots.push_back(ref); // it may still have requests to refuse
        }
    }
    return !context.free_slots.empty() || !returning;
}
// Waits while an ended actor's last turn is just returning. True if the next actor
// takes the slot of an ended one.
static bool reuse_slot_locked(OresSourceRootContextV1 &context, std::unique_lock<std::mutex> &guard) {
    while (context.next_actor_slot > max_actor_slots && !free_slot_locked(context)) {
        guard.unlock();
        std::this_thread::yield();
        guard.lock();
    }
    return context.next_actor_slot > max_actor_slots;
}
// The code of a general actor's frame, if it is an image loaded into the program.
// The program's request actors are in the context, an image's are in the image.
static const MailImage *loaded_image(const OresSourceRootContextV1 &context) {
    return active_task && active_task->image && active_task->image != context.mail_program ? active_task->image : nullptr;
}
// Main (0), a task or a turn of a general actor spawns a request actor, and only that
// one may stop it or wait for its end.
static int32_t add_request_actor_locked(OresSourceRootContextV1 &context, std::unique_lock<std::mutex> &guard, int64_t caller,
                                        LocalActor &&entry, LocalActor *&out) {
    const bool reuse = reuse_slot_locked(context, guard);
    OresNativeActorRef parent{};
    const auto admission = spawn_parent_locked(context, entry.under_workers, parent);
    if (admission != ORES_SOURCE_OP_OK)
        return admission;
    if (reuse && context.free_slots.empty()) {
        (caller ? active_task->operation_failure : context.terminal_failure) = io_failure(EAGAIN, "E_SPAWN_QUOTA: native actor limit");
        return ORES_SOURCE_OP_DENIED;
    }
    entry.id = context.new_handle();
    entry.owner_task = caller;
    if (const auto *image = loaded_image(context))
        entry.lease = std::make_shared<MailLease>(*image);
    entry.ref = spawn_registered_actor_locked(context, parent, entry.under_workers, reuse);
    if (!entry.ref.scheduler_domain)
        return ORES_SOURCE_OP_DENIED;
    out = &context.add_actor(std::move(entry));
    context.request_slots.resize(max_actor_slots + 1);
    context.request_slots[out->ref.actor_slot] = out;
    if (caller)
        active_task->actor_authority.insert(out->id);
    return ORES_SOURCE_OP_OK;
}
static int32_t spawn_actor_v1(uint64_t descriptor, const int64_t *arguments,
                              uint64_t count, int64_t *out, bool under_workers) {
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    (void)arguments;
    if (!context || caller < 0 || !out || count)
        return ORES_SOURCE_OP_DENIED;
    const auto *image = loaded_image(*context);
    const auto &descriptors = image ? image->request_actors : context->descriptors;
    if (descriptor >= descriptors.size())
        return ORES_SOURCE_OP_DENIED;
    LocalActor entry;
    entry.under_workers = under_workers;
    entry.descriptor = &descriptors[descriptor];
    LocalActor *actor = nullptr;
    std::unique_lock<std::mutex> guard(context->mailbox_mutex);
    const auto status = add_request_actor_locked(*context, guard, caller, std::move(entry), actor);
    if (status == ORES_SOURCE_OP_OK)
        *out = actor->id;
    return status;
}
extern "C" int32_t ores_source_cli_actor_spawn(uint64_t descriptor, const int64_t *arguments,
                                                uint64_t count, int64_t *out) {
    return spawn_actor_v1(descriptor, arguments, count, out, false);
}
extern "C" int32_t ores_source_cli_actor_spawn_under_workers_v1(uint64_t descriptor, const int64_t *arguments,
                                                                 uint64_t count, int64_t *out) {
    return spawn_actor_v1(descriptor, arguments, count, out, true);
}
static bool admit_deadline(OresSourceRootContextV1 &context, Request &request, std::optional<int64_t> ms) {
    if (!ms) return true;
    if (*ms <= 0 || *ms > INT32_MAX) {
        request.timed_out = *ms == 0;
        fail_request(context, request, ORES_SOURCE_REQUEST_SEND_ERROR, io_failure(EINVAL, "invalid timeout_ms"));
        return false;
    }
    request.deadline = now_ns() + static_cast<uint64_t>(*ms) * 1000000;
    return true;
}

static int32_t actor_request_v1(int64_t actor, int64_t payload, std::optional<int64_t> ms, int64_t *out_future) {
    int64_t task_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(task_id, pending, true);
    if (!context || !out_future || pending->kind != PendingKind::none ||
        (task_id > 0 && !active_task->actor_authority.count(actor)) ||
        (task_id < 0 && !active_actor->actor->actor_authority.count(actor)))
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->actors.find(actor);
    if (found == context->actors.end() || !found->second.descriptor || context->requests.size() >= max_handles)
        return ORES_SOURCE_OP_DENIED;
    auto request = std::make_unique<Request>();
    request->id = context->new_handle();
    request->caller_task = task_id;
    request->actor = actor;
    if (!snapshot(found->second.descriptor->payload, payload, request->payload))
        return ORES_SOURCE_OP_DENIED;
    const auto id = request->id;
    auto *bound = request.get();
    context->requests.emplace(id, std::move(request));
    if (!admit_deadline(*context, *bound, ms)) {
        *out_future = id;
        return ORES_SOURCE_OP_OK;
    }
    const auto admitted = ores_native_actor_scheduler_try_send_receipted(context->scheduler, found->second.ref,
                                                                      static_cast<uint64_t>(id), &bound->sequence);
    if (admitted != ORES_NATIVE_SEND_ACCEPTED)
        fail_request(*context, *bound, ORES_SOURCE_REQUEST_SEND_ERROR, io_failure(ECANCELED, "actor admission denied"));
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_request(int64_t actor, int64_t payload, int64_t *out) {
    return actor_request_v1(actor, payload, std::nullopt, out);
}
extern "C" int32_t ores_source_cli_actor_ask(int64_t actor, int64_t payload, int64_t ms, int64_t *out) {
    return actor_request_v1(actor, payload, ms, out);
}
extern "C" int32_t ores_source_cli_actor_stage_reply(int64_t mail, int64_t reply, OresSourceErrorV1 *error) {
    if (!active_actor || !active_actor->request || !active_actor->actor->descriptor || !error ||
        active_actor->request->id != mail || active_actor->actor->descriptor->unary)
        return ORES_SOURCE_OP_DENIED;
    auto &invocation = *active_actor;
    uint64_t sequence = 0;
    if (!ores_native_actor_scheduler_current_data_mail_sequence(invocation.owner->scheduler, invocation.actor->ref,
                                                                &sequence) || sequence != invocation.request->sequence)
        return ORES_SOURCE_OP_DENIED;
    if (invocation.request->reply)
        return failure(io_failure(EALREADY, "reply already staged"), error);
    TransferValue value;
    if (!snapshot(invocation.actor->descriptor->reply, reply, value))
        return ORES_SOURCE_OP_DENIED;
    invocation.request->reply = std::move(value);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_await_request(int64_t future, int64_t pc) {
    int64_t task_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(task_id, pending, true);
    if (!context || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->requests.find(future);
    if (found == context->requests.end() || found->second->caller_task != task_id)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->kind = PendingKind::actor_request;
    pending->pc = pc;
    pending->future = future;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_actor_request_result(OresSourceRequestReceiptV1 *out) {
    int64_t task_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(task_id, pending, true);
    if (!context || !out || pending->kind != PendingKind::actor_request || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->requests.find(pending->future);
    if (found == context->requests.end() || found->second->caller_task != task_id ||
        !(found->second->completed || found->second->timed_out) || found->second->abandoned)
        return ORES_SOURCE_OP_DENIED;
    auto &request = *found->second;
    if (!context->actors.at(request.actor).descriptor)
        return ORES_SOURCE_OP_DENIED;
    OresSourceRequestReceiptV1 receipt{};
    if (request.timed_out) {
        receipt.kind = ORES_SOURCE_REQUEST_ERR;
        receipt.error_phase = ORES_SOURCE_REQUEST_REPLY_ERROR;
        if (!publish_failure(io_failure(ETIMEDOUT, "Request timed out"), receipt.error))
            return ORES_SOURCE_OP_DENIED;
    } else if (request.reply) {
        receipt.kind = ORES_SOURCE_REQUEST_OK;
        if (!materialize(*request.reply, receipt.value))
            return ORES_SOURCE_OP_DENIED;
    } else {
        receipt.kind = ORES_SOURCE_REQUEST_ERR;
        receipt.error_phase = request.error_phase;
        if (!request.error || !publish_failure(*request.error, receipt.error))
            return ORES_SOURCE_OP_DENIED;
    }
    *out = receipt;
    if (request.completed)
        context->requests.erase(found);
    else
        request.abandoned = true;
    *pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_stop(int64_t actor) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || caller_id < 0)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->actors.find(actor);
    if (found != context->actors.end() && found->second.mail) {
        if (found->second.mail->lane)
            return ORES_SOURCE_OP_DENIED;
        ATTO_SCHEDULE_RECORD("O %lld %lld", (long long)caller_id, (long long)actor);
        mail_stop_locked(*context, found->second);
        return ORES_SOURCE_OP_OK;
    }
    if (found == context->actors.end() || found->second.owner_task != caller_id)
        return ORES_SOURCE_OP_DENIED;
    if (found->second.under_workers && found->second.stopped
            && found->second.terminal_kind == ORES_NATIVE_CONTROL_PANIC)
        return ORES_SOURCE_OP_OK;
    if (!stop_actor_locked(*context, found->second))
        return ORES_SOURCE_OP_DENIED;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_await_done(int64_t actor, int64_t pc) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || caller_id < 0 || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->actors.find(actor);
    if (found == context->actors.end() ||
        (!found->second.mail && (found->second.owner_task != caller_id ||
                                 (!found->second.stopped && !found->second.stop_requested))))
        return ORES_SOURCE_AWAIT_DENIED;
    pending->kind = PendingKind::actor_done;
    pending->future = actor;
    pending->pc = pc;
    pending->owner_task = caller_id;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_actor_done_result_v2(OresSourceErrorV1 *error) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || !error || caller_id < 0 || pending->kind != PendingKind::actor_done || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        const auto &actor = context->actors.at(pending->future);
        if (actor.mail && actor.end_error) {
            auto &failed = caller_id ? active_task->operation_failure : context->terminal_failure;
            failed = *actor.end_error;
            *pending = {};
            return failure(*failed, error);
        }
    }
    return ores_source_cli_actor_done_result();
}
extern "C" int32_t ores_source_cli_actor_done_result(void) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || caller_id < 0 || pending->kind != PendingKind::actor_done || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto &actor = context->actors.at(pending->future);
    if (actor.mail) {
        *pending = {};
        return ORES_SOURCE_OP_OK; // the process exit code reports a failed general actor
    }
    if (actor.owner_task != caller_id)
        return ORES_SOURCE_OP_DENIED;
    const auto failed = actor.termination_failed;
    *pending = {};
    return failed ? ORES_SOURCE_OP_DENIED : ORES_SOURCE_OP_OK;
}
// A general actor can be reached by whoever holds its reference, also after it
// stopped. The other profiles name the tasks that may use an actor.
static bool may_capture_actor(int64_t caller, const LocalActor &actor) {
    return actor.mail || (!actor.stopped && (!caller || active_task->actor_authority.count(actor.id)));
}
// A task that ended waits for its await, but it no longer runs. A program can keep many of those in a list.
static bool tasks_full(const OresSourceRootContextV1 &context) {
    const auto &tasks = context.tasks;
    if (tasks.size() < max_tasks)
        return false;
    const auto running = std::count_if(tasks.begin(), tasks.end(), [](const auto &task) {
        return !task.second->completed && task.second->watched.empty();
    });
    return static_cast<size_t>(running) >= max_tasks || tasks.size() >= max_kept_tasks;
}
extern "C" int32_t ores_source_cli_task_spawn(OresSourceTaskInitV1 init, OresSourceTaskResumeV1 resume,
    OresSourceTaskRetireV1 retire, const int64_t *captures, uint64_t count, uint64_t actor_mask,
    uint64_t text_mask, const OresSourceValueShapeV1 *shape, int64_t *out_future) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || caller_id < 0 || pending->kind != PendingKind::none || !init || !resume || !shape || !out_future ||
        (count && !captures) || count > 16 || (actor_mask & text_mask) || ((actor_mask | text_mask) >> count) ||
        !valid_shape(*shape) || (!mail_frame() && tasks_full(*context)) ||
        scope_refuses_child(*context, active_task))
        return ORES_SOURCE_OP_DENIED;
    auto task = std::make_unique<OresSourceTaskContextV1>();
    task->owner = context;
    task->id = context->new_handle();
    task->owner_task = caller_id;
    const auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    task->scope_id = stack.empty() ? 0 : stack.back();
    task->in_cleanup = caller_id ? active_task->in_cleanup || cleaning(*context, *active_task) : cleaning(*context, *context);
    task->init = init;
    task->resume = resume;
    task->retire = retire;
    task->result_shape = *shape;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    for (uint64_t i = 0; i < count; ++i) {
        TaskCapture capture;
        capture.value = captures[i];
        if (actor_mask & (UINT64_C(1) << i)) {
            const auto actor = context->actors.find(capture.value);
            if (actor == context->actors.end() || !may_capture_actor(caller_id, actor->second))
                return ORES_SOURCE_OP_DENIED;
            task->actor_authority.insert(capture.value);
        } else if (text_mask & (UINT64_C(1) << i)) {
            capture.text = string_value(capture.value);
            if (!capture.text || capture.text->size() > max_output_record || !valid_text(*capture.text))
                return ORES_SOURCE_OP_DENIED;
        }
        task->captures.push_back(std::move(capture));
    }
    const auto id = task->id;
    if (auto *const parent = mail_frame())
        return mail_task_spawn(*parent, std::move(task), out_future);
    context->tasks.emplace(id, std::move(task));
    if (ores_native_actor_scheduler_try_schedule_task(context->scheduler, context->root, id) != ORES_NATIVE_TASK_ACCEPTED) {
        context->tasks.erase(id);
        return ORES_SOURCE_OP_DENIED;
    }
    const auto scope = context->tasks.at(id)->scope_id;
    if (scope)
        context->scopes.at(scope).children.insert(id);
    ATTO_SCHEDULE_RECORD("T %lld %lld", (long long)caller_id, (long long)id);
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_storage(OresSourceTaskContextV1 *task, uint64_t bytes,
                                                 uint64_t alignment, void **out) {
    if (!task || active_task != task || !out || !bytes || bytes > 64u * 1024 * 1024 ||
        alignment < sizeof(void *) || alignment > 4096 || (alignment & (alignment - 1)))
        return ORES_SOURCE_OP_DENIED;
    if (!task->storage) {
        if (task->home)
            task->storage = mail_storage(*task->home, bytes, alignment, task->storage_block);
        else if (posix_memalign(&task->storage, alignment, bytes))
            return ORES_SOURCE_OP_DENIED;
        else
            std::memset(task->storage, 0, bytes);
        if (!task->storage)
            return ORES_SOURCE_OP_DENIED;
        task->storage_size = bytes;
        task->storage_alignment = alignment;
    }
    if (bytes != task->storage_size || alignment != task->storage_alignment)
        return ORES_SOURCE_OP_DENIED;
    *out = task->storage;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_capture(OresSourceTaskContextV1 *task, uint64_t index, int64_t *out) {
    if (!task || active_task != task || !out || index >= task->captures.size())
        return ORES_SOURCE_OP_DENIED;
    const auto &capture = task->captures[index];
    const auto restored = capture.text ? publish_string(*capture.text) : capture.value;
    if (capture.text && !restored)
        return ORES_SOURCE_OP_DENIED;
    *out = restored;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_await(int64_t future, int64_t pc) {
    if (auto *const parent = mail_frame())
        return mail_task_await(*parent, future, pc);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || pc <= 0 || pending->kind != PendingKind::none || !context->tasks.count(future) ||
        context->tasks.at(future)->owner_task != caller_id || context->tasks.at(future)->result_discarded)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    pending->kind = PendingKind::task_join;
    pending->owner_task = caller_id;
    pending->future = future;
    pending->pc = pc;
    if (context->tasks.at(future)->cancelled && failed_scope(*context, active_task))
        return ORES_SOURCE_AWAIT_PARKED; // the turn that follows stops the body
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
// What a channel carried may hold channels and actors, which the receiver may use from now on.
static bool thaw_result(const OresSourceTaskContextV1 &task, const OresSourceValueAccessV2 *access, int64_t &out) {
    const auto caller = io_caller();
    const auto capabilities = channel_transfer_access(caller);
    return ores::source_transfer::thaw(*task.result_layout, access, *task.result_v2, out, task.operation ? &capabilities : nullptr);
}
static int32_t task_outcome(const OresSourceTaskContextV1 &task, const OresSourceValueAccessV2 *access, int64_t &out, OresSourceErrorV1 &error) {
    if (task.result_layout && task.result_v2)
        return thaw_result(task, access, out) ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
    // The recursive-provider caller can join an authenticated flat task
    // in the same source graph, just as mixed selection already can.
    if (!task.result_layout && task.result)
        return materialize(*task.result, out) ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
    return failed_task_status(task, error);
}
extern "C" int32_t ores_source_cli_task_result(int64_t *out, OresSourceErrorV1 *error) {
    if (auto *const parent = mail_frame()) {
        const auto *const task = out && error ? mail_joined_task(*parent) : nullptr;
        return task && !task->result_layout ? mail_task_taken(*parent, task_outcome(*task, nullptr, *out, *error)) : ORES_SOURCE_OP_DENIED;
    }
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || !out || !error || pending->kind != PendingKind::task_join || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(pending->future);
    if (found == context->tasks.end() || !found->second->completed || found->second->owner_task != caller_id)
        return ORES_SOURCE_OP_DENIED;
    const auto &task = *found->second;
    if (task.result_layout)
        return ORES_SOURCE_OP_DENIED;
    const auto status = task_outcome(task, nullptr, *out, *error);
    erase_retired_task_locked(*context, found);
    *pending = {};
    return status;
}
static int32_t spawn_actor_v2(uint64_t descriptor, const int64_t *args, uint64_t count,
                              const OresSourceValueAccessV2 *access, int64_t *out_future, bool under_workers) {
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    if (!context || caller < 0 || !out_future || (count && !args))
        return ORES_SOURCE_OP_DENIED;
    const auto *image = loaded_image(*context);
    const auto &descriptors = image ? image->request_actors_v2 : context->descriptors_v2;
    if (descriptor >= descriptors.size())
        return ORES_SOURCE_OP_DENIED;
    const auto &signature = descriptors[descriptor];
    if (count != signature.init_count)
        return ORES_SOURCE_OP_DENIED;
    LocalActor entry;
    entry.descriptor_v2 = &signature;
    entry.init_values.resize(count);
    for (uint64_t i = 0; i < count; ++i)
        if (!ores::source_transfer::freeze_owned(signature.init_shapes[i], access, args[i], entry.init_values[i]))
            return ORES_SOURCE_OP_DENIED;
    entry.under_workers = under_workers;
    LocalActor *added = nullptr;
    std::unique_lock<std::mutex> guard(context->mailbox_mutex);
    const auto status = add_request_actor_locked(*context, guard, caller, std::move(entry), added);
    if (status != ORES_SOURCE_OP_OK)
        return status;
    auto &actor = *added;
    if (ores_native_actor_scheduler_try_send(context->scheduler, actor.ref, 0) != ORES_NATIVE_SEND_ACCEPTED) {
        actor.init_completed = true;
        actor.init_error = io_failure(EAGAIN, "actor initialization admission failed");
        require(stop_actor_locked(*context, actor));
    }
    *out_future = actor.id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_spawn_v2(uint64_t descriptor, const int64_t *args, uint64_t count,
                                                   const OresSourceValueAccessV2 *access, int64_t *out_future) {
    return spawn_actor_v2(descriptor, args, count, access, out_future, false);
}
extern "C" int32_t ores_source_cli_actor_spawn_under_workers_v2(uint64_t descriptor, const int64_t *args, uint64_t count,
                                                                const OresSourceValueAccessV2 *access, int64_t *out_future) {
    return spawn_actor_v2(descriptor, args, count, access, out_future, true);
}
// A general actor can be awaited by any holder and any number of times. The
// older profile keeps its single root-owned await.
static OresSourceRootContextV1 *spawn_waiter(int64_t &caller_id, Pending *&pending) {
    auto *context = request_caller(caller_id, pending, true);
    return caller_id < 0 ? nullptr : context;
}
extern "C" int32_t ores_source_cli_actor_await_spawn_v2(int64_t future, int64_t pc) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = spawn_waiter(caller_id, pending);
    if (!context || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->actors.find(future);
    if (found == context->actors.end() ||
        (!found->second.mail &&
         (found->second.owner_task != caller_id || !found->second.descriptor_v2 || found->second.spawn_consumed)))
        return ORES_SOURCE_AWAIT_DENIED;
    pending->kind = PendingKind::actor_spawn;
    pending->pc = pc;
    pending->future = future;
    pending->owner_task = caller_id;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_actor_spawn_result_v2(int64_t *out, OresSourceErrorV1 *error) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = spawn_waiter(caller_id, pending);
    if (!context || !out || !error || pending->kind != PendingKind::actor_spawn || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    auto &actor = context->actors.at(pending->future);
    if (!actor.init_completed || (!actor.mail && actor.spawn_consumed))
        return ORES_SOURCE_OP_DENIED;
    int32_t result = ORES_SOURCE_OP_OK;
    if (actor.init_error) {
        (caller_id ? active_task->operation_failure : context->terminal_failure) = *actor.init_error;
        result = failure(*actor.init_error, error);
    } else
        *out = pending->future;
    actor.spawn_consumed = true;
    *pending = {};
    return result;
}
static int32_t actor_request_v2(int64_t actor_id, uint64_t protocol, int64_t payload, std::optional<int64_t> ms,
                                                     const OresSourceValueAccessV2 *access, int64_t *out_future) {
    int64_t task_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(task_id, pending, true);
    if (!context || !out_future || pending->kind != PendingKind::none ||
        (task_id > 0 && !active_task->actor_authority.count(actor_id)) ||
        (task_id < 0 && !active_actor->actor->actor_authority.count(actor_id)))
        return ORES_SOURCE_OP_DENIED;
    const OresSourceActorProtocolV2 *signature = nullptr;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        const auto found = context->actors.find(actor_id);
        if (found == context->actors.end() || !found->second.descriptor_v2 || !found->second.spawn_consumed ||
            protocol >= found->second.descriptor_v2->protocol_count || context->requests.size() >= max_handles)
            return ORES_SOURCE_OP_DENIED;
        signature = &found->second.descriptor_v2->protocols[protocol];
    }
    auto request = std::make_unique<Request>();
    request->caller_task = task_id;
    request->actor = actor_id;
    request->protocol = protocol;
    request->reply_layout = &signature->reply;
    ores::source_transfer::FrozenValue value;
    if (!ores::source_transfer::freeze_owned(signature->payload, access, payload, value))
        return ORES_SOURCE_OP_DENIED;
    request->payload_v2 = std::move(value);
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto &actor = context->actors.at(actor_id);
    const auto id = context->new_handle();
    request->id = id;
    auto *bound = request.get();
    context->requests.emplace(id, std::move(request));
    if (!admit_deadline(*context, *bound, ms)) {
        *out_future = id;
        return ORES_SOURCE_OP_OK;
    }
    if (!actor.initialized || ores_native_actor_scheduler_try_send_receipted(context->scheduler, actor.ref,
            static_cast<uint64_t>(id), &bound->sequence) != ORES_NATIVE_SEND_ACCEPTED)
        fail_request(*context, *bound, ORES_SOURCE_REQUEST_SEND_ERROR, io_failure(ECANCELED, "actor admission denied"));
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_request_v2(int64_t actor, uint64_t protocol, int64_t payload,
                                                     const OresSourceValueAccessV2 *access, int64_t *out) {
    return actor_request_v2(actor, protocol, payload, std::nullopt, access, out);
}
extern "C" int32_t ores_source_cli_actor_ask_v2(int64_t actor, uint64_t protocol, int64_t payload, int64_t ms,
                                                 const OresSourceValueAccessV2 *access, int64_t *out) {
    return actor_request_v2(actor, protocol, payload, ms, access, out);
}
extern "C" int32_t ores_source_cli_actor_stage_reply_v2(int64_t mail, int64_t reply, OresSourceErrorV1 *error) {
    if (!active_actor || !active_actor->request || !active_actor->actor->descriptor_v2 || !error ||
        active_actor->request->id != mail || active_actor->actor->descriptor_v2->unary)
        return ORES_SOURCE_OP_DENIED;
    auto &invocation = *active_actor;
    uint64_t sequence = 0;
    if (!ores_native_actor_scheduler_current_data_mail_sequence(invocation.owner->scheduler, invocation.actor->ref,
                                                                &sequence) || sequence != invocation.request->sequence)
        return ORES_SOURCE_OP_DENIED;
    if (invocation.request->reply_v2)
        return failure(io_failure(EALREADY, "reply already staged"), error);
    const auto &protocol = invocation.actor->descriptor_v2->protocols[invocation.request->protocol];
    ores::source_transfer::FrozenValue frozen;
    if (!ores::source_transfer::freeze_owned(protocol.reply, &invocation.actor->access, reply, frozen))
        return ORES_SOURCE_OP_DENIED;
    invocation.request->reply_v2 = std::move(frozen);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_request_result_v2(const OresSourceValueAccessV2 *access,
                                                            OresSourceRequestReceiptV1 *out) {
    int64_t task_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(task_id, pending, true);
    if (!context || !out || pending->kind != PendingKind::actor_request || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->requests.find(pending->future);
    if (found == context->requests.end() || found->second->caller_task != task_id ||
        !(found->second->completed || found->second->timed_out) || found->second->abandoned)
        return ORES_SOURCE_OP_DENIED;
    auto &request = *found->second;
    if (!request.reply_layout)
        return ORES_SOURCE_OP_DENIED;
    OresSourceRequestReceiptV1 receipt{};
    if (request.timed_out) {
        receipt.kind = ORES_SOURCE_REQUEST_ERR;
        receipt.error_phase = ORES_SOURCE_REQUEST_REPLY_ERROR;
        if (!publish_failure(io_failure(ETIMEDOUT, "Request timed out"), receipt.error))
            return ORES_SOURCE_OP_DENIED;
    } else if (request.reply_v2) {
        receipt.kind = ORES_SOURCE_REQUEST_OK;
        if (!ores::source_transfer::thaw(*request.reply_layout, access,
                                        *request.reply_v2, receipt.value))
            return ORES_SOURCE_OP_DENIED;
    } else {
        receipt.kind = ORES_SOURCE_REQUEST_ERR;
        receipt.error_phase = request.error_phase;
        if (!request.error || !publish_failure(*request.error, receipt.error))
            return ORES_SOURCE_OP_DENIED;
    }
    *out = receipt;
    if (request.completed)
        context->requests.erase(found);
    else
        request.abandoned = true;
    *pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_actor_storage_v2(OresSourceGenericActorContextV1 *invocation, uint64_t bytes,
                                                     uint64_t alignment, void **out) {
    if (!invocation || invocation != active_actor || (!invocation->actor->descriptor_v2 && !invocation->actor->descriptor_pipe) || !out || !bytes ||
        bytes > 64u * 1024 * 1024 || alignment < sizeof(void *) || alignment > 4096 || (alignment & (alignment - 1)) ||
        !ores_native_actor_scheduler_is_current_actor(invocation->owner->scheduler, invocation->actor->ref))
        return ORES_SOURCE_OP_DENIED;
    auto &actor = *invocation->actor;
    if (!actor.storage) {
        if (posix_memalign(&actor.storage, alignment, bytes))
            return ORES_SOURCE_OP_DENIED;
        std::memset(actor.storage, 0, bytes);
        actor.storage_size = bytes;
        actor.storage_alignment = alignment;
    }
    if (bytes != actor.storage_size || alignment != actor.storage_alignment)
        return ORES_SOURCE_OP_DENIED;
    *out = actor.storage;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_spawn_v2(OresSourceTaskPrepareV2 prepare, OresSourceTaskInitV1 init,
    OresSourceTaskResumeV1 resume, OresSourceTaskRetireV1 retire, const int64_t *captures, uint64_t count,
    uint64_t actor_mask, uint64_t text_mask, uint64_t channel_mask, const OresSourceValueLayoutV2 *layout,
    int64_t *out_future) {
    return ores_source_cli_task_spawn_v3(prepare, init, resume, retire, captures, count, actor_mask, text_mask,
                                         channel_mask, 0, 0, 0, layout, out_future);
}
extern "C" int32_t ores_source_cli_task_spawn_v3(OresSourceTaskPrepareV2 prepare, OresSourceTaskInitV1 init,
                                                 OresSourceTaskResumeV1 resume, OresSourceTaskRetireV1 retire,
                                                 const int64_t *captures, uint64_t count, uint64_t actor_mask,
                                                 uint64_t text_mask, uint64_t channel_mask, uint64_t connection_mask,
                                                 uint64_t reader_mask, uint64_t writer_mask,
                                                 const OresSourceValueLayoutV2 *layout, int64_t *out_future) {
    int64_t caller_id = 0;
    Pending *caller_pending = nullptr;
    auto *context = request_caller(caller_id, caller_pending, true);
    uint64_t all_masks = 0;
    for (const auto mask : {actor_mask, text_mask, channel_mask, connection_mask, reader_mask, writer_mask}) {
        if (all_masks & mask)
            return ORES_SOURCE_OP_DENIED;
        all_masks |= mask;
    }
    if (!context || caller_id < 0 || caller_pending->kind != PendingKind::none || !prepare || !init || !resume ||
        !layout || !out_future || (count && !captures) || count > 16 || (all_masks >> count) ||
        !ores::source_transfer::valid_layout(*layout) || (!mail_frame() && tasks_full(*context)) ||
        scope_refuses_child(*context, active_task))
        return ORES_SOURCE_OP_DENIED;
    auto task = std::make_unique<OresSourceTaskContextV1>();
    task->owner = context;
    task->id = context->new_handle();
    task->owner_task = caller_id;
    const auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    task->scope_id = stack.empty() ? 0 : stack.back();
    task->in_cleanup = caller_id ? active_task->in_cleanup || cleaning(*context, *active_task) : cleaning(*context, *context);
    task->prepare_v2 = prepare;
    task->init = init;
    task->resume = resume;
    task->retire = retire;
    task->result_layout = *layout;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    std::vector<std::pair<int64_t, ores::source_tcp::Kind>> moves;
    std::set<int64_t> moved_handles;
    for (uint64_t i = 0; i < count; ++i) {
        TaskCapture capture;
        capture.value = captures[i];
        const auto bit = UINT64_C(1) << i;
        if (actor_mask & bit) {
            const auto actor = context->actors.find(capture.value);
            if (actor == context->actors.end() || !may_capture_actor(caller_id, actor->second))
                return ORES_SOURCE_OP_DENIED;
            task->actor_authority.insert(capture.value);
        } else if (text_mask & bit) {
            capture.text = string_value(capture.value);
            if (!capture.text || capture.text->size() > max_output_record || !valid_text(*capture.text))
                return ORES_SOURCE_OP_DENIED;
        } else if (channel_mask & bit) {
            if (!context->channels.count(capture.value) || (caller_id && !active_task->channel_authority.count(capture.value)))
                return ORES_SOURCE_OP_DENIED;
            task->channel_authority.insert(capture.value);
            context->channels.at(capture.value).shared = true;
        } else if ((connection_mask | reader_mask | writer_mask) & bit) {
            using ores::source_tcp::Kind;
            const Kind kind = (connection_mask & bit) ? Kind::connection
                              : (reader_mask & bit)   ? Kind::reader
                                                      : Kind::writer;
            if (!moved_handles.insert(capture.value).second ||
                !context->network.can_move(capture.value, caller_id, kind))
                return ORES_SOURCE_OP_DENIED;
            moves.emplace_back(capture.value, kind);
        }
        task->captures.push_back(std::move(capture));
    }
    const auto id = task->id;
    if (auto *const parent = mail_frame())
        return mail_task_spawn(*parent, std::move(task), out_future);
    context->tasks.emplace(id, std::move(task));
    if (ores_native_actor_scheduler_try_schedule_task(context->scheduler, context->root, id) != ORES_NATIVE_TASK_ACCEPTED) {
        context->tasks.erase(id);
        return ORES_SOURCE_OP_DENIED;
    }
    for (const auto &[handle, kind] : moves)
        require(context->network.move(handle, caller_id, id, kind));
    const auto scope = context->tasks.at(id)->scope_id;
    if (scope)
        context->scopes.at(scope).children.insert(id);
    ATTO_SCHEDULE_RECORD("T %lld %lld", (long long)caller_id, (long long)id);
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_discard_result(int64_t future) {
    if (auto *const parent = mail_frame())
        return mail_task_discard(*parent, future);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || caller_id < 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(future);
    if (found == context->tasks.end() || found->second->owner_task != caller_id || found->second->result_discarded ||
        found->second->waiter.slot_generation)
        return ORES_SOURCE_OP_DENIED;
    found->second->result_discarded = true;
    if (found->second->completed && !unheard(*found->second))
        erase_retired_task_locked(*context, found);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_cancel(int64_t future) {
    if (auto *const parent = mail_frame()) {
        if (!mail_own_task(*parent, future))
            return ORES_SOURCE_OP_DENIED;
        mail_cancel_task(*parent->owner, *parent->home->mail, future);
        return ORES_SOURCE_OP_OK;
    }
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(future);
    if (found == context->tasks.end()) {
        const auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
        for (const auto scope : stack)
            if (context->scopes.at(scope).children.count(future))
                return ORES_SOURCE_OP_OK;
        return ORES_SOURCE_OP_DENIED;
    }
    if (found->second->owner_task != caller_id)
        return ORES_SOURCE_OP_DENIED;
    cancel_task_locked(*context, *found->second);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_result_v2(const OresSourceValueAccessV2 *access, int64_t *out,
                                                  OresSourceErrorV1 *error) {
    if (auto *const parent = mail_frame()) {
        const auto *const task = out && error ? mail_joined_task(*parent) : nullptr;
        return task ? mail_task_taken(*parent, task_outcome(*task, access, *out, *error)) : ORES_SOURCE_OP_DENIED;
    }
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || !out || !error || pending->kind != PendingKind::task_join || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(pending->future);
    if (found == context->tasks.end() || !found->second->completed || found->second->owner_task != caller_id)
        return ORES_SOURCE_OP_DENIED;
    const auto status = task_outcome(*found->second, access, *out, *error);
    erase_retired_task_locked(*context, found);
    *pending = {};
    return status;
}
#include "AttoSourceThreadOperationsV1.inc"
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
#include "AttoSourceFileOperationsV1.inc"
#endif
extern "C" int32_t ores_source_cli_task_scratch_begin_v2(OresSourceTaskContextV1 *task) {
    if (!task || active_task != task || task->scratch || !ores_record_region_scratch_begin_exclusive())
        return ORES_SOURCE_OP_DENIED;
    if (!ores_string_region_scratch_begin()) {
        (void)ores_record_region_scratch_end();
        return ORES_SOURCE_OP_DENIED;
    }
    task->scratch = true;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_scratch_end_v2(OresSourceTaskContextV1 *task) {
    if (!task || active_task != task || !task->scratch)
        return ORES_SOURCE_OP_DENIED;
    const bool records = ores_record_region_scratch_end();
    const bool strings = ores_string_region_scratch_end();
    task->scratch = false;
    return records && strings ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t ores_source_cli_channel_new_v2(uint64_t capacity, const OresSourceValueLayoutV2 *layout,
                                                   int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !layout || !out || capacity > max_channel_capacity ||
        !ores::source_transfer::valid_layout(*layout))
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    reap_retired_channels_locked(context);
    if (context.channels.size() >= max_channels)
        return ORES_SOURCE_OP_DENIED;
    const auto id = context.new_handle();
    LocalChannel channel;
    channel.capacity = static_cast<size_t>(capacity);
    channel.owner_task = caller.task;
    channel.layout = *layout;
    context.channels.emplace(id, std::move(channel));
    if (caller.task)
        active_task->channel_authority.insert(id);
    *out = id;
    return ORES_SOURCE_OP_OK;
}
// Under a chosen schedule a channel operation always ends the turn, because
// tasks may be interleaved at every await even where this runtime goes on.
static inline int32_t channel_await(OresSourceRootContextV1 &context, Pending &pending) {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        return ORES_SOURCE_AWAIT_PARKED;
#endif
    return complete_pending(context, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_channel_write_v2(int64_t channel, int64_t value,
                                                     const OresSourceValueAccessV2 *access, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &context = *caller.root;
    auto &pending = *caller.pending;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto *owned = owned_channel(caller, channel);
        if (!owned)
            return ORES_SOURCE_AWAIT_DENIED;
        ores::source_transfer::FrozenValue snapshot_value;
        auto capabilities = channel_transfer_access(caller);
        if (!ores::source_transfer::freeze_owned(owned->layout, access, value, snapshot_value, &capabilities))
            return ORES_SOURCE_AWAIT_DENIED;
        pending.kind = PendingKind::channel_write;
        pending.future = channel;
        pending.pc = pc;
        pending.owner_task = caller.task;
        pending.order = ++context.channel_order;
        pending.value = std::move(snapshot_value);
    }
    return channel_await(context, pending);
}
extern "C" int32_t ores_source_cli_channel_write_result_v2(void) {
    const auto caller = io_caller();
    if (!caller || caller.pending->kind != PendingKind::channel_write || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    const auto result = caller.pending->write_error ? ORES_SOURCE_OP_ERROR : ORES_SOURCE_OP_OK;
    *caller.pending = {};
    return result;
}
extern "C" int32_t ores_source_cli_channel_write_checked_result_v2(OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !error || caller.pending->kind != PendingKind::channel_write || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    const int32_t result =
        caller.pending->write_error ? failure(*caller.pending->write_error, error) : ORES_SOURCE_OP_OK;
    *caller.pending = {};
    return result;
}
extern "C" int32_t ores_source_cli_channel_try_write_v2(int64_t channel, int64_t value,
                                                        const OresSourceValueAccessV2 *access, int64_t *outcome) {
    const auto caller = io_caller();
    if (!caller || !outcome || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto *owned = owned_channel(caller, channel);
    if (!owned)
        return ORES_SOURCE_OP_DENIED;
    if (owned->closed) {
        *outcome = ORES_SOURCE_TRY_WRITE_CLOSED;
        return ORES_SOURCE_OP_OK;
    }
    if (!has_room(context, channel, *owned) || !owned->started_writes.empty()) {
        *outcome = ORES_SOURCE_TRY_WRITE_FULL;
        return ORES_SOURCE_OP_OK;
    }
    ores::source_transfer::FrozenValue transferred;
    auto capabilities = channel_transfer_access(caller);
    if (!ores::source_transfer::freeze(owned->layout, access, value, transferred, &capabilities))
        return ORES_SOURCE_OP_DENIED;
    owned->values.push_back(std::move(transferred));
    if (!ores::source_transfer::consume_moved_bytes(owned->values.back())) {
        owned->values.pop_back();
        return ORES_SOURCE_OP_DENIED;
    }
    ATTO_SCHEDULE_RECORD("Q %lld w %lld", (long long)caller.task, (long long)channel);
    *outcome = ORES_SOURCE_TRY_WRITE_ACCEPTED;
    notify_local_waits(context);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_channel_try_read_v2(int64_t channel, const OresSourceValueAccessV2 *access,
                                                       int64_t *ready, int64_t *out, OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !ready || !out || !error || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto *owned = owned_channel(caller, channel);
    if (!owned)
        return ORES_SOURCE_OP_DENIED;
    if (owned->values.empty()) {
        if (owned->closed)
            return failure(channel_closed_failure(), error);
        *ready = 0;
        return ORES_SOURCE_OP_OK;
    }
    if (!owned->started_reads.empty()) { // the value is for somebody who came before
        *ready = 0;
        return ORES_SOURCE_OP_OK;
    }
    auto capabilities = channel_transfer_access(caller);
    if (!ores::source_transfer::thaw(owned->layout, access, owned->values.front(), *out, &capabilities))
        return ORES_SOURCE_OP_DENIED;
    ATTO_SCHEDULE_RECORD("Q %lld r %lld", (long long)caller.task, (long long)channel);
    owned->values.pop_front();
    if (owned->once)
        owned->closed = owned->owner_retired = context.retired_channels = true;
    *ready = 1;
    notify_local_waits(context);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_channel_depth_v2(int64_t channel, int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !out)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    const auto *owned = owned_channel(caller, channel);
    if (!owned)
        return ORES_SOURCE_OP_DENIED;
    *out = static_cast<int64_t>(owned->values.size());
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_channel_close_v2(int64_t channel) {
    const auto caller = io_caller();
    if (!caller)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    auto *owned = owned_channel(caller, channel);
    if (!owned)
        return ORES_SOURCE_OP_DENIED;
    owned->closed = true;
    notify_local_waits(*caller.root);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_channel_is_closed_v1(int64_t channel, int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !out)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    const auto *const owned = owned_channel(caller, channel);
    if (!owned)
        return ORES_SOURCE_OP_DENIED;
    *out = owned->closed;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_channel_hand_over_v1(int64_t channel, int64_t future) {
    const auto caller = io_caller();
    if (!caller || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto *const owned = owned_channel(caller, channel);
    const auto task = context.tasks.find(future);
    if (!owned || owned->owner_task != caller.task || owned->once || task == context.tasks.end() ||
        task->second->owner_task != caller.task || !task->second->channel_authority.count(channel))
        return ORES_SOURCE_OP_DENIED;
    owned->once = true;
    owned->owner_task = future;
    if (owned->values.empty() || task->second->completed)
        owned->closed = owned->owner_retired = context.retired_channels = true;
    if (caller.task)
        active_task->channel_authority.erase(channel);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_channel_read_v2(int64_t channel, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &pending = *caller.pending;
    {
        std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
        const auto *const owned = owned_channel(caller, channel);
        if (!owned)
            return ORES_SOURCE_AWAIT_DENIED;
        pending.kind = PendingKind::channel_read;
        pending.future = channel;
        pending.pc = pc;
        pending.owner_task = caller.task;
        pending.order = ++caller.root->channel_order;
        if (!owned->capacity)
            notify_local_waits(*caller.root, &pending); // a writer may have waited for this
    }
    return channel_await(*caller.root, pending);
}
extern "C" int32_t ores_source_cli_channel_read_result_v2(const OresSourceValueAccessV2 *access, int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !out || caller.pending->kind != PendingKind::channel_read || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &pending = *caller.pending;
    if (pending.write_error) {
        pending = {};
        return ORES_SOURCE_OP_ERROR;
    }
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    const auto &layout = caller.root->channels.at(pending.future).layout;
    auto capabilities = channel_transfer_access(caller);
    if (!pending.value || !ores::source_transfer::thaw(layout, access, *pending.value, *out, &capabilities))
        return ORES_SOURCE_OP_DENIED;
    pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_channel_read_checked_result_v2(const OresSourceValueAccessV2 *access, int64_t *out,
                                                                  OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !out || !error || caller.pending->kind != PendingKind::channel_read || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &pending = *caller.pending;
    if (!pending.write_error)
        return ores_source_cli_channel_read_result_v2(access, out);
    const int32_t result = failure(*pending.write_error, error);
    pending = {};
    return result;
}
static int32_t start_channel_operation(PendingKind kind, int64_t channel, int64_t value, const OresSourceValueAccessV2 *access,
                                       int64_t *out_future) {
    static constexpr OresSourceValueNodeV2 zero{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0};
    static constexpr OresSourceValueLayoutV2 nothing{&zero, 1, nullptr, 0, 0}; // what a write gives
    const bool writes = kind == PendingKind::channel_write;
    const auto caller = io_caller();
    if (!caller || !out_future || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto *const owned = owned_channel(caller, channel);
    if (!owned || tasks_full(context))
        return ORES_SOURCE_OP_DENIED;
    auto operation = std::make_unique<OresSourceTaskContextV1>();
    operation->owner = &context;
    operation->owner_task = caller.task;
    operation->operation = true;
    operation->result_layout = writes ? nothing : owned->layout;
    auto &pending = operation->pending;
    if (writes) {
        ores::source_transfer::FrozenValue sent, done;
        const auto capabilities = channel_transfer_access(caller);
        if (!ores::source_transfer::freeze_owned(owned->layout, access, value, sent, &capabilities) ||
            !ores::source_transfer::freeze_owned(nothing, nullptr, 0, done))
            return ORES_SOURCE_OP_DENIED;
        pending.value = std::move(sent);
        operation->result_v2 = std::move(done);
    }
    const auto id = operation->id = context.new_handle();
    const auto &stack = caller.task ? active_task->scope_stack : context.scope_stack;
    operation->scope_id = stack.empty() ? 0 : stack.back();
    if (operation->scope_id)
        context.scopes.at(operation->scope_id).children.insert(id);
    pending.kind = kind;
    pending.future = channel;
    pending.owner_task = id;
    pending.order = ++context.channel_order;
    context.tasks.emplace(id, std::move(operation));
    started_queue(*owned, kind).push_back(id);
    context.started_channels.insert(channel);
    ATTO_SCHEDULE_RECORD("T %lld %lld", (long long)caller.task, (long long)id);
    ATTO_SCHEDULE_RECORD("K %lld %d %lld", (long long)id, static_cast<int>(kind), (long long)channel);
    notify_local_waits(context);
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_channel_start_read_v1(int64_t channel, int64_t *out_future) {
    return start_channel_operation(PendingKind::channel_read, channel, 0, nullptr, out_future);
}
extern "C" int32_t atto_source_channel_start_write_v1(int64_t channel, int64_t value, const OresSourceValueAccessV2 *access,
                                                      int64_t *out_future) {
    return start_channel_operation(PendingKind::channel_write, channel, value, access, out_future);
}
extern "C" int32_t ores_source_cli_select_mixed_v2(const OresSourceSelectArmV2 *arms, uint64_t count, int64_t cursor,
                                                   int64_t pc) {
    const auto caller = io_caller();
    if (!caller || !arms || !count || count > 32 || cursor < 0 || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &context = *caller.root;
    std::set<std::pair<int64_t, int64_t>> unique;
    for (uint64_t i = 0; i < count; ++i) {
        const auto arm = arms[i];
        if (!unique.emplace(arm.kind, arm.capability).second)
            return ORES_SOURCE_AWAIT_DENIED;
        switch (arm.kind) {
        case ORES_SOURCE_SELECT_STREAM:
            if (!owns_stream(caller, arm.capability))
                return ORES_SOURCE_AWAIT_DENIED;
            if (context.streams.at(arm.capability).lease || (!context.streams.at(arm.capability).stdin_stream &&
                                                             !context.streams.at(arm.capability).initial_released))
                return ORES_SOURCE_AWAIT_DENIED;
            break;
        case ORES_SOURCE_SELECT_CHANNEL:
            if (!context.channels.count(arm.capability) ||
                (caller.task && !active_task->channel_authority.count(arm.capability)))
                return ORES_SOURCE_AWAIT_DENIED;
            break;
        case ORES_SOURCE_SELECT_TASK:
            if (!context.tasks.count(arm.capability) || context.tasks.at(arm.capability)->owner_task != caller.task)
                return ORES_SOURCE_AWAIT_DENIED;
            break;
        default:
            return ORES_SOURCE_AWAIT_DENIED;
        }
    }
    auto &pending = *caller.pending;
    pending.kind = PendingKind::mixed_select;
    pending.mixed_arms.assign(arms, arms + count);
    pending.inline_cursor = static_cast<size_t>(static_cast<uint64_t>(cursor) % count);
    pending.pc = pc;
    pending.owner_task = caller.task;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        pending.order = ++context.channel_order;
        if (std::any_of(pending.mixed_arms.begin(), pending.mixed_arms.end(), [&](const auto &arm) {
                return arm.kind == ORES_SOURCE_SELECT_CHANNEL && !context.channels.at(arm.capability).capacity;
            }))
            notify_local_waits(context, &pending); // a writer may have waited for this
    }
    return complete_pending(context, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_select_mixed_result_v2(const OresSourceValueAccessV2 *access,
                                                           OresSourceMixedReceiptV2 *out) {
    const auto caller = io_caller();
    if (!caller || !out || caller.pending->kind != PendingKind::mixed_select || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    auto &pending = *caller.pending;
    const auto arm = pending.mixed_arms.at(pending.mixed_ordinal);
    OresSourceMixedReceiptV2 receipt{};
    receipt.ordinal = static_cast<int64_t>(pending.mixed_ordinal);
    receipt.kind = arm.kind;
    receipt.status = ORES_SOURCE_SELECT_VALUE;
    if (arm.kind == ORES_SOURCE_SELECT_STREAM) {
        if (!pending.line)
            return ORES_SOURCE_OP_DENIED;
        const auto &line = *pending.line;
        if (line.kind == ORES_SOURCE_LINE_VALUE) {
            receipt.value = publish_string(line.text);
            if (!receipt.value)
                return ORES_SOURCE_OP_DENIED;
        } else if (line.kind == ORES_SOURCE_LINE_EOF)
            receipt.status = ORES_SOURCE_SELECT_EOF;
        else {
            receipt.status = ORES_SOURCE_SELECT_ERROR;
            if (!publish_failure(line.error, receipt.error))
                return ORES_SOURCE_OP_DENIED;
        }
    } else if (arm.kind == ORES_SOURCE_SELECT_CHANNEL) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        auto capabilities = channel_transfer_access(caller);
        if (pending.write_error) {
            receipt.status = ORES_SOURCE_SELECT_ERROR;
            if (!publish_failure(*pending.write_error, receipt.error))
                return ORES_SOURCE_OP_DENIED;
        } else if (!pending.value || !ores::source_transfer::thaw(context.channels.at(arm.capability).layout, access,
                                                                  *pending.value, receipt.value, &capabilities))
            return ORES_SOURCE_OP_DENIED;
    } else {
        const auto found = context.tasks.find(arm.capability);
        if (found == context.tasks.end() || !found->second->completed)
            return ORES_SOURCE_OP_DENIED;
        const auto &task = *found->second;
        if (task.result_layout && task.result_v2) {
            if (!thaw_result(task, access, receipt.value))
                return ORES_SOURCE_OP_DENIED;
        } else if (task.result) {
            if (!materialize(*task.result, receipt.value))
                return ORES_SOURCE_OP_DENIED;
        } else {
            const auto status = failed_task_status(task, receipt.error);
            if (status == ORES_SOURCE_OP_DENIED) {
                erase_retired_task_locked(context, found);
                pending = {};
                return status;
            }
            receipt.status = status == ORES_SOURCE_OP_RAISED ? ORES_SOURCE_SELECT_RAISED : ORES_SOURCE_SELECT_ERROR;
        }
        erase_retired_task_locked(context, found);
    }
    *out = receipt;
    pending = {};
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_try_read_line(int64_t stream, int64_t *ready, OresSourceLineReceiptV1 *out) {
    const auto caller = io_caller();
    if (!caller || !ready || !out || caller.pending->kind != PendingKind::none || !owns_stream(caller, stream))
        return ORES_SOURCE_OP_DENIED;
    auto &endpoint = caller.root->streams.at(stream);
    if (endpoint.lease || (!endpoint.stdin_stream && !endpoint.initial_released))
        return ORES_SOURCE_OP_DENIED;
    auto line = poll_line(endpoint);
    if (!line) {
        *ready = 0;
        return ORES_SOURCE_OP_OK;
    }
    OresSourceLineReceiptV1 receipt{};
    receipt.kind = line->kind;
    if (line->kind == ORES_SOURCE_LINE_VALUE) {
        receipt.text = publish_string(line->text);
        if (!receipt.text)
            return ORES_SOURCE_OP_DENIED;
    } else if (line->kind == ORES_SOURCE_LINE_ERROR && !publish_failure(line->error, receipt.error))
        return ORES_SOURCE_OP_DENIED;
    *out = receipt;
    *ready = 1;
    return ORES_SOURCE_OP_OK;
}
static int32_t open_task_scope(int64_t *out, bool block) {
    if (auto *const parent = mail_frame())
        return mail_scope_begin(*parent, out, block);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || caller_id < 0 || !out || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    if (stack.size() >= 32)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto id = context->new_handle();
    TaskScope scope;
    scope.owner_task = caller_id;
    scope.block = block;
    scope.depth = frame_unwinding(*context, active_task).cleanups;
    context->scopes.emplace(id, std::move(scope));
    stack.push_back(id);
    *out = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_scope_begin(int64_t *out) {
    return open_task_scope(out, false);
}
extern "C" int32_t ores_source_cli_task_scope_open(int64_t *out) {
    return open_task_scope(out, true);
}
extern "C" int32_t ores_source_cli_task_scope_close(int64_t scope_id, int64_t cancel, int64_t pc) {
    if (auto *const parent = mail_frame())
        return mail_scope_close(*parent, scope_id, cancel != 0, pc);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || caller_id < 0 || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    auto *const scope = close_scope(*context, active_task, scope_id, cancel != 0);
    if (!scope)
        return ORES_SOURCE_AWAIT_DENIED;
    for (const auto id : scope->children) {
        const auto child = context->tasks.find(id);
        if (child == context->tasks.end())
            continue;
        child->second->scope_id = scope_id;
        if (cancel)
            cancel_task_locked(*context, *child->second);
    }
    pending->kind = PendingKind::task_scope;
    pending->pc = pc;
    pending->future = scope_id;
    pending->owner_task = caller_id;
    // A stopped body goes on in a new turn, as a frame that is not unwinding.
    return !scope->stopped && complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_task_scope_finish(int64_t scope_id, int64_t pc) {
    if (auto *const parent = mail_frame())
        return mail_scope_finish(*parent, scope_id, pc);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    if (stack.empty() || stack.back() != scope_id)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    auto &scope = context->scopes.at(scope_id);
    if (scope.owner_task != caller_id || scope.finishing)
        return ORES_SOURCE_AWAIT_DENIED;
    scope.finishing = true;
    for (const auto id : scope.children) {
        const auto child = context->tasks.find(id);
        if (child != context->tasks.end())
            cancel_task_locked(*context, *child->second);
    }
    pending->kind = PendingKind::task_scope;
    pending->pc = pc;
    pending->future = scope_id;
    pending->owner_task = caller_id;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
static void move_to_scope_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task, int64_t to) {
    context.scopes.at(task.scope_id).children.erase(task.id);
    task.scope_id = to;
    if (!to)
        return;
    auto &scope = context.scopes.at(to);
    scope.children.insert(task.id);
    if (joins_failed_scope(scope, task))
        for (const auto id : scope.children) {
            const auto child = context.tasks.find(id);
            if (child != context.tasks.end())
                cancel_task_locked(context, *child->second);
        }
}
extern "C" int32_t ores_source_cli_task_hand_over(int64_t future) {
    if (auto *const parent = mail_frame())
        return mail_hand_over(*parent, future);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || caller_id < 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    const auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(future);
    if (stack.empty() || found == context->tasks.end() || found->second->owner_task != caller_id || found->second->scope_id != stack.back())
        return ORES_SOURCE_OP_OK;
    move_to_scope_locked(*context, *found->second, stack.size() > 1 ? stack[stack.size() - 2] : 0);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_future_watch_v1(const OresSourceValueAccessV2 *access, int64_t futures, int64_t *out_future) {
    static constexpr OresSourceValueNodeV2 zero{ORES_SOURCE_VALUE_INT, 0, 0, 0, 0, 0};
    static constexpr OresSourceValueLayoutV2 number{&zero, 1, nullptr, 0, 0};
    const auto caller = io_caller();
    if (!caller || !out_future || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    std::vector<int64_t> watched;
    int64_t count = 1;
    if (access && (!access->size || !access->get || !access->size(access->context, futures, &count) || count < 0 ||
                   static_cast<size_t>(count) > max_kept_tasks))
        return ORES_SOURCE_OP_DENIED;
    for (int64_t i = 0; i < count; ++i) {
        int64_t future = futures;
        if (access && !access->get(access->context, futures, i, &future))
            return ORES_SOURCE_OP_DENIED;
        const auto found = context.tasks.find(future);
        if (found == context.tasks.end() || found->second->owner_task != caller.task || found->second->result_discarded)
            return ORES_SOURCE_OP_DENIED;
        watched.push_back(future);
    }
    if (context.tasks.size() >= max_kept_tasks)
        return ORES_SOURCE_OP_DENIED;
    auto watch = std::make_unique<OresSourceTaskContextV1>();
    watch->owner = &context;
    watch->owner_task = caller.task;
    watch->operation = true;
    watch->result_layout = number;
    watch->watched = std::move(watched);
    const auto id = watch->id = context.new_handle();
    auto &added = *context.tasks.emplace(id, std::move(watch)).first->second;
    context.watches.insert(id);
    ATTO_SCHEDULE_RECORD("T %lld %lld", (long long)caller.task, (long long)id);
    if (watch_over(context, added))
        end_watch_locked(context, added);
    *out_future = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_future_state_v1(int64_t future, int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !out)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    const auto found = caller.root->tasks.find(future);
    if (found == caller.root->tasks.end() || found->second->owner_task != caller.task)
        return ORES_SOURCE_OP_DENIED;
    const auto &task = *found->second;
    *out = !task.completed ? ATTO_SOURCE_FUTURE_RUNS
        : !failed_future(task) ? ATTO_SOURCE_FUTURE_GAVE_A_VALUE
        : task.cancelled       ? ATTO_SOURCE_FUTURE_WAS_CANCELLED
                               : ATTO_SOURCE_FUTURE_FAILED;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_task_end_cancelled_v1(void) {
    const auto caller = io_caller();
    if (!caller || !caller.task || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(caller.root->mailbox_mutex);
    cancel_task_locked(*caller.root, *active_task);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_keep(int64_t future) {
    if (auto *const parent = mail_frame())
        return mail_keep(*parent, future);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || caller_id < 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    const auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->tasks.find(future);
    if (found == context->tasks.end() || found->second->owner_task != caller_id)
        return ORES_SOURCE_OP_OK;
    found->second->kept = true;
    const auto scope = keeping_scope(stack, found->second->scope_id, [&](int64_t id) { return context->scopes.at(id).block; });
    if (scope != found->second->scope_id)
        move_to_scope_locked(*context, *found->second, scope);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_task_scope_result(void) {
    if (auto *const parent = mail_frame())
        return mail_scope_result(*parent);
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending);
    if (!context || pending->kind != PendingKind::task_scope || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &stack = caller_id ? active_task->scope_stack : context->scope_stack;
    if (stack.empty() || stack.back() != pending->future)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->scopes.find(pending->future);
    if (found == context->scopes.end() || found->second.owner_task != caller_id || !scope_finished(*context, found->second))
        return ORES_SOURCE_OP_DENIED;
    int32_t status = ORES_SOURCE_OP_OK;
    auto &failure = caller_id ? active_task->operation_failure : context->terminal_failure;
    for (const auto id : found->second.children) {
        const auto child = context->tasks.find(id);
        if (child == context->tasks.end())
            continue; // Its affine result was already consumed by this scope.
        auto &task = *child->second;
        if (task.kept && !task.panicked) {
            task.scope_id = 0;
            task.heard = true;
            continue;
        }
        if (task.operation && !task.completed) {
            orphan_started_locked(task);
            continue;
        }
        if (task.panicked)
            status = ORES_SOURCE_OP_DENIED;
        else if (!found->second.block && unheard(task) && status == ORES_SOURCE_OP_OK) {
            // The first failed child describes the failure of the scope.
            status = task.raised ? ORES_SOURCE_OP_RAISED : ORES_SOURCE_OP_ERROR;
            failure = std::move(task.error);
        }
        context->tasks.erase(child);
    }
    if (found->second.block)
        status = scope_status(found->second, status == ORES_SOURCE_OP_DENIED, failure);
    context->scopes.erase(found);
    stack.pop_back();
    *pending = {};
    return status;
}
// Called on every entry of a frame that has cleanup. Bit 0: the frame belongs
// to an actor, where a panic skips the cleanup. Bit 1: this entry only delivers
// a cancellation.
extern "C" int32_t ores_source_cli_cleanup_state(void *frame) {
    if (!frame)
        return 0;
    auto *unwinding = frame == active_task ? &active_task->unwinding : frame == active ? &active->unwinding : nullptr;
    if (!unwinding)
        return 0;
    unwinding->has_cleanup = true;
    if (unwinding->active) // a cancelled receive cleans up like any other frame
        return std::exchange(unwinding->deliver, false) ? 2 : 0;
    return frame == active_task && active_task->home ? 1 : 0;
}
// A cleanup of the running frame begins, or is over. A failed `task scope` does
// not cut it short: the body stops at its next wait behind it.
extern "C" int32_t ores_source_cli_cleanup_running(int64_t begins) {
    auto *const context = active_task ? active_task->owner : active;
    if (!context)
        return ORES_SOURCE_OP_DENIED;
    // Others read it to cancel the frame. A frame of an actor stays on one lane.
    std::unique_lock<std::mutex> guard(context->mailbox_mutex, std::defer_lock);
    if (!active_task || !active_task->home)
        guard.lock();
    auto &running = frame_unwinding(*context, active_task).cleanups;
    if (begins)
        ++running;
    else if (running)
        --running;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_panicked(int64_t error) {
    if (active_task && active_task->home && active_task->home->mail && !active_task->guest_error)
        active_task->guest_error = guest_failure(error);
    return ORES_SOURCE_OP_OK;
}
// A panic that ended a cleanup. It is the outcome of the frame already, unless
// the frame was cancelled: that stays the outcome, so the panic is reported.
extern "C" int32_t ores_source_cli_cleanup_failed(int64_t error) {
    if (error > 0)
        (void)ores_source_cli_panicked(error);
    auto *context = active_task ? active_task->owner : active;
    if (!context || !(active_task ? active_task->unwinding.active : active->unwinding.active))
        return ORES_SOURCE_OP_OK;
    (active_task ? active_task->unwinding : active->unwinding).failed = true;
    const auto failure = error > 0 ? guest_failure(error) : std::nullopt;
    const std::string text = "cleanup after cancellation failed" + (failure ? ": " + failure->message : "") + "\n";
    if (context->stdio[2] >= 0)
        (void)!::write(context->stdio[2], text.data(), text.size());
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_stream_subscribe(int64_t stream, int64_t max_bytes, int64_t *out) {
    const auto caller = io_caller();
    if (!caller || !out || max_bytes <= 0 || static_cast<uint64_t>(max_bytes) > max_line ||
        caller.pending->kind != PendingKind::none || !owns_stream(caller, stream))
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    auto &endpoint = context.streams.at(stream);
    if (endpoint.lease || (!endpoint.stdin_stream && !endpoint.initial_released))
        return ORES_SOURCE_OP_DENIED;
    for (const auto &[id, plan] : context.plans) {
        (void)id;
        if (std::find(plan.streams.begin(), plan.streams.end(), stream) != plan.streams.end())
            return ORES_SOURCE_OP_DENIED;
    }
    const auto id = context.new_handle();
    context.stream_leases.emplace(id, StreamLease{stream, caller.task, static_cast<size_t>(max_bytes), false});
    endpoint.lease = id;
    *out = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_stream_request(int64_t lease, int64_t credit, OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !error || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    const auto found = caller.root->stream_leases.find(lease);
    if (found == caller.root->stream_leases.end() || found->second.owner_task != caller.task)
        return ORES_SOURCE_OP_DENIED;
    if (credit != 1 || found->second.credit)
        return failure(io_failure(EOVERFLOW, "stream demand exceeds bounded credit"), error);
    found->second.credit = true;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_stream_next(int64_t lease, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &context = *caller.root;
    const auto found = context.stream_leases.find(lease);
    if (found == context.stream_leases.end() || found->second.owner_task != caller.task || !found->second.credit)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &pending = *caller.pending;
    found->second.credit = false;
    pending.kind = PendingKind::read;
    pending.stream = found->second.stream;
    pending.max_read_bytes = found->second.max_bytes;
    pending.pc = pc;
    pending.owner_task = caller.task;
    return complete_pending(context, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_stream_close(int64_t lease) {
    const auto caller = io_caller(true);
    if (!caller || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    const auto found = context.stream_leases.find(lease);
    if (found == context.stream_leases.end() || found->second.owner_task != caller.task)
        return ORES_SOURCE_OP_DENIED;
    context.streams.at(found->second.stream).lease = 0;
    context.stream_leases.erase(found);
    return ORES_SOURCE_OP_OK;
}
namespace {
bool same_pipe_layout(const OresSourceValueLayoutV2 &a, uint64_t ai, const OresSourceValueLayoutV2 &b, uint64_t bi) {
    const auto &left = a.nodes[ai];
    const auto &right = b.nodes[bi];
    if (left.kind != right.kind || left.schema != right.schema || left.child_count != right.child_count ||
        left.writable_fields != right.writable_fields)
        return false;
    for (uint64_t i = 0; i < left.child_count; ++i)
        if (!same_pipe_layout(a, a.edges[left.child_begin + i], b, b.edges[right.child_begin + i]))
            return false;
    return true;
}
} // namespace
static int32_t spawn_pipe(uint64_t descriptor, const int64_t *args, uint64_t count,
    const OresSourceValueAccessV2 *access, uint64_t mailbox_capacity, int64_t *out_actor, bool under_workers) {
    const auto caller = io_caller();
    if (!caller || !out_actor || mailbox_capacity != 1 || (count && !args) ||
        descriptor >= caller.root->pipe_descriptors.size() || caller.root->next_actor_slot > max_local_actors)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    const auto &signature = context.pipe_descriptors[descriptor];
    if (count != signature.init_count)
        return ORES_SOURCE_OP_DENIED;
    LocalActor entry;
    entry.owner_task = caller.task;
    entry.descriptor_pipe = &signature;
    entry.init_values.resize(count);
    for (uint64_t i = 0; i < count; ++i) {
        if (signature.init_actor_mask & (UINT64_C(1) << i)) {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            const auto actor = context.actors.find(args[i]);
            if (actor == context.actors.end() || actor->second.stopped || !actor->second.initialized ||
                (caller.task && !active_task->actor_authority.count(args[i])))
                return ORES_SOURCE_OP_DENIED;
            entry.actor_authority.insert(args[i]);
        }
        if (!ores::source_transfer::freeze_owned(signature.init_shapes[i], access, args[i], entry.init_values[i]))
            return ORES_SOURCE_OP_DENIED;
    }
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    OresNativeActorRef parent{};
    const auto admission = spawn_parent_locked(context, under_workers, parent);
    if (admission != ORES_SOURCE_OP_OK)
        return admission;
    const auto id = context.new_handle();
    entry.id = id;
    entry.under_workers = under_workers;
    entry.ref = spawn_registered_actor_locked(context, parent, under_workers);
    if (!entry.ref.scheduler_domain)
        return ORES_SOURCE_OP_DENIED;
    auto &actor = context.add_actor(std::move(entry));
    if (ores_native_actor_scheduler_try_send(context.scheduler, actor.ref, 0) != ORES_NATIVE_SEND_ACCEPTED) {
        actor.init_completed = true;
        actor.init_error = io_failure(EAGAIN, "pipeline stage initialization admission failed");
        require(stop_actor_locked(context, actor));
    }
    if (caller.task)
        active_task->actor_authority.insert(id);
    *out_actor = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_pipe_spawn(uint64_t descriptor, const int64_t *args, uint64_t count,
    const OresSourceValueAccessV2 *access, uint64_t mailbox_capacity, int64_t *out_actor) {
    return spawn_pipe(descriptor, args, count, access, mailbox_capacity, out_actor, false);
}
extern "C" int32_t ores_source_cli_pipe_spawn_under_workers_v1(uint64_t descriptor, const int64_t *args, uint64_t count,
    const OresSourceValueAccessV2 *access, uint64_t mailbox_capacity, int64_t *out_actor) {
    return spawn_pipe(descriptor, args, count, access, mailbox_capacity, out_actor, true);
}
extern "C" int32_t ores_source_cli_pipe_open(int64_t stream, const int64_t *actors, uint64_t stage_count,
    const uint64_t *capacities, uint64_t capacity_count, int64_t *out_graph, OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !actors || !capacities || !out_graph || !error || !stage_count || stage_count > 16 ||
        capacity_count != stage_count + 1 || !owns_stream(caller, stream))
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &endpoint = context.streams.at(stream);
    if (endpoint.lease || !endpoint.stdin_stream)
        return failure(io_failure(EINVAL, "pipeline source stream unavailable"), error);
    PipeGraph graph;
    graph.owner_task = caller.task;
    graph.stream = stream;
    std::set<int64_t> unique;
    const OresSourceValueLayoutV2 *previous = nullptr;
    for (uint64_t i = 0; i < stage_count; ++i) {
        const auto found = context.actors.find(actors[i]);
        if (found == context.actors.end() || !found->second.descriptor_pipe || found->second.graph ||
            found->second.owner_task != caller.task || !unique.insert(actors[i]).second)
            return failure(io_failure(EINVAL, "pipeline stage capability invalid"), error);
        const auto &signature = *found->second.descriptor_pipe;
        if ((!previous && signature.input.nodes[signature.input.root].kind != ORES_SOURCE_VALUE_STRING) ||
            (previous && !same_pipe_layout(*previous, previous->root, signature.input, signature.input.root)))
            return failure(io_failure(EINVAL, "pipeline edge type mismatch"), error);
        previous = &signature.output;
        graph.stages.push_back(actors[i]);
    }
    if (!previous || previous->nodes[previous->root].kind != ORES_SOURCE_VALUE_STRING)
        return failure(io_failure(EINVAL, "pipeline sink requires String"), error);
    for (uint64_t i = 0; i < capacity_count; ++i) {
        if (!capacities[i] || capacities[i] > 32)
            return failure(io_failure(EOVERFLOW, "pipeline edge capacity exceeded"), error);
        PipeEdge edge;
        edge.capacity = static_cast<size_t>(capacities[i]);
        graph.edges.push_back(std::move(edge));
    }
    const auto id = context.new_handle();
    graph.id = id;
    context.pipe_graphs.emplace(id, std::move(graph));
    for (uint64_t i = 0; i < stage_count; ++i) {
        auto &actor = context.actors.at(actors[i]);
        actor.graph = id;
        actor.stage_index = static_cast<size_t>(i);
    }
    endpoint.lease = id;
    *out_graph = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_pipe_await_done(int64_t graph_id, int64_t pc) {
    const auto caller = io_caller();
    if (!caller || pc <= 0 || caller.pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.pipe_graphs.find(graph_id);
    if (found == context.pipe_graphs.end() || found->second.owner_task != caller.task || found->second.consumed)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &pending = *caller.pending;
    pending.kind = PendingKind::pipe_graph;
    pending.future = graph_id;
    pending.owner_task = caller.task;
    pending.pc = pc;
    return complete_local_pending_locked(context, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_pipe_done_result(OresSourceErrorV1 *error) {
    const auto caller = io_caller();
    if (!caller || !error || caller.pending->kind != PendingKind::pipe_graph || !caller.pending->completed)
        return ORES_SOURCE_OP_DENIED;
    auto &context = *caller.root;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    auto &graph = context.pipe_graphs.at(caller.pending->future);
    if (graph.consumed || !graph.completed || graph.owner_task != caller.task)
        return ORES_SOURCE_OP_DENIED;
    graph.consumed = true;
    context.streams.at(graph.stream).lease = 0;
    *caller.pending = {};
    return graph.error ? failure(*graph.error, error) : ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_cli_pipe_emit(int64_t mail, int64_t value, int64_t pc) {
    if (!active_actor || !active_actor->actor->descriptor_pipe || !active_actor->request ||
        active_actor->request->id != mail || pc <= 0)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &invocation = *active_actor;
    auto &actor = *invocation.actor;
    auto &context = *invocation.owner;
    if (!ores_native_actor_scheduler_is_current_actor(context.scheduler, actor.ref) ||
        actor.pipe_pending.kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    ores::source_transfer::FrozenValue frozen;
    if (!ores::source_transfer::freeze_owned(actor.descriptor_pipe->output, &actor.access, value, frozen))
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (actor.pipe_cancelled || actor.stop_requested || context.pipe_graphs.at(actor.graph).error)
        return ORES_SOURCE_AWAIT_DENIED;
    auto &pending = actor.pipe_pending;
    pending.kind = PendingKind::pipe_emit;
    pending.pc = pc;
    pending.future = actor.graph;
    pending.stream = static_cast<int64_t>(actor.stage_index + 1);
    pending.value = std::move(frozen);
    return complete_local_pending_locked(context, pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t ores_source_cli_pipe_emit_result(void) {
    if (!active_actor || !active_actor->actor->descriptor_pipe || !active_actor->request)
        return ORES_SOURCE_OP_DENIED;
    auto &actor = *active_actor->actor;
    auto &context = *active_actor->owner;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (actor.pipe_pending.kind != PendingKind::pipe_emit || !actor.pipe_pending.completed)
        return ORES_SOURCE_OP_DENIED;
    actor.pipe_pending = {};
    return context.pipe_graphs.at(actor.graph).error ? ORES_SOURCE_OP_DENIED : ORES_SOURCE_OP_OK;
}

// General actor operations called by compiled guests.
// Ordinals and layouts in a call belong to the image that made the call.
static const MailImage *mail_caller(OresSourceRootContextV1 &context) {
    return active_task && active_task->image ? active_task->image : context.mail_program;
}
static int32_t mail_reserve(OresSourceRootContextV1 &context, int64_t caller, uint64_t index, bool workers, LocalActor *&out,
                            std::vector<ores::source_transfer::FrozenValue> values = {}) {
    if (mail_saved_turn())
        return ORES_SOURCE_OP_DENIED;
    const auto &image = *mail_caller(context);
    const auto &descriptor = *image.descriptors[index];
    if (descriptor.serial & ATTO_SOURCE_MAIL_ACTOR_HOSTED) // nothing would keep its state or take its outputs
        return ORES_SOURCE_OP_DENIED;
    LocalActor entry;
    entry.init_values = std::move(values);
    entry.mail = std::make_shared<MailActor>();
    entry.mail->type = image.types[index];
    entry.mail->route = {MailLease(image), &descriptor};
    entry.mail->code = entry.mail->route;
    entry.mail->name.assign(descriptor.name_utf8, descriptor.name_bytes);
    // An actor's own spawn inherits the supervisor that authorized the actor.
    const bool under_workers = workers || (active_task && active_task->home && active_task->home->under_workers);
    entry.isolated = (descriptor.serial & ORES_SOURCE_MAIL_ACTOR_ISOLATED) && !one_carrier_only();
    PoolClaim claim{context}; // outlives the lock: giving a place back takes it
    if (entry.isolated) {
        Failure refusal;
        if (!claim.take(refusal)) {
            (caller ? active_task->operation_failure : context.terminal_failure) = std::move(refusal);
            return ORES_SOURCE_OP_ERROR;
        }
    }
    std::unique_lock<std::mutex> guard(context.mailbox_mutex);
    const bool reuse = !entry.isolated && reuse_slot_locked(context, guard);
    OresNativeActorRef parent{};
    const auto admission = spawn_parent_locked(context, under_workers, parent);
    if (admission != ORES_SOURCE_OP_OK)
        return admission;
    if (reuse && context.free_slots.empty()) {
        (caller ? active_task->operation_failure : context.terminal_failure) =
            io_failure(EAGAIN, "E_SPAWN_QUOTA: native actor limit");
        return ORES_SOURCE_OP_DENIED;
    }
    entry.id = context.new_handle();
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    mail_start_code_locked(context, entry);
#endif
    const auto &state = *entry.mail->code.descriptor;
    const auto arrays = mail_array_kinds(state.state_kinds, state.state_count);
    entry.mail->memory = atto::runtime::ActorMemory::create(state.state_count);
    // Not in the heap of the actor whose turn this is.
    if (!arrays.empty() && entry.mail->memory)
        entry.mail->arrays = MailArrays::open(arrays, *entry.mail->memory);
    if (!entry.mail->memory || (!arrays.empty() && !entry.mail->arrays)) {
        (caller ? active_task->operation_failure : context.terminal_failure) =
            io_failure(ENOMEM, "E_SPAWN_QUOTA: no memory for another actor heap");
        return ORES_SOURCE_OP_DENIED;
    }
    entry.owner_task = caller;
    entry.under_workers = under_workers;
    entry.ref = entry.isolated ? claim.pool->ref : spawn_registered_actor_locked(context, parent, entry.under_workers, reuse);
    if (!entry.ref.scheduler_domain)
        return ORES_SOURCE_OP_DENIED;
    const auto id = entry.id;
    out = &context.add_actor(std::move(entry));
    if (out->isolated) {
        out->pool = std::move(claim.pool);
        out->pool->actor = out;
    } else
        context.mail_slots[out->ref.actor_slot] = out;
    ATTO_SCHEDULE_RECORD("A %lld %llu %lld %zu %llu", (long long)id, (unsigned long long)out->ref.actor_slot,
                         (long long)caller, out->mail->type, (unsigned long long)(descriptor.serial & ORES_SOURCE_MAIL_ACTOR_SERIAL));
    ++context.mail_unspawned;
    if (active_task && active_task->home) {
        out->mail->parent = active_task->home;
        out->mail->parent->mail->children.emplace(id, out);
    }
    return ORES_SOURCE_OP_OK;
}
static bool mail_init_values(const OresSourceMailActorDescriptorV1 &descriptor, const int64_t *args, uint64_t count,
                             const OresSourceValueAccessV2 *access, std::vector<ores::source_transfer::FrozenValue> &values) {
    if (count != descriptor.init_count || (count && !args))
        return false;
    values.resize(count);
    for (uint64_t i = 0; i < count; ++i)
        if (!ores::source_transfer::freeze_owned(descriptor.init_shapes[i], access, args[i], values[i]))
            return false;
    return true;
}
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
extern "C" void atto_source_mail_site_v1(const uint8_t *sites, uint64_t row) {
    mail_site = {sites, row};
}
// What the running turn, hook or main said about its failure. Null for other code.
static MailFault *mail_running_fault() {
    auto *main = active_task || active_actor ? nullptr : current();
    return main ? &main->mail_fault : active_task && active_task->home ? &active_task->fault : nullptr;
}
extern "C" void atto_source_mail_fault_v1(const uint8_t *sites, uint64_t row, uint64_t reason) {
    // The first one is where it began. Callers that pass the failure on name it again.
    auto *fault = mail_running_fault();
    if (!sites || !reason || !fault || fault->reason)
        return;
    *fault = {sites, row, std::min<uint64_t>(reason, std::size(mail_fault_reasons) - 1)};
}
extern "C" void atto_source_mail_caught_v1(const uint8_t *sites, uint64_t row) {
    auto *fault = mail_running_fault();
    auto *context = active_task ? active_task->owner : current();
    if (!sites || !fault || !context)
        return;
    const auto began = std::exchange(*fault, {});
    if (context->config.actor_events < 0 || (active_task && active_task->home->mail->hidden))
        return;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto *image = mail_caller(*context);
    if (!image)
        return;
    const auto origin = began.reason ? mail_named_site_locked(*image, began.sites, began.row) : 0;
    auto &events = active_task ? active_task->home->mail->events : context->mail_events;
    events.add(context->mail_event_sequence, image->id, MailEventKind::caught, 0, 0, mail_named_site_locked(*image, sites, row),
               static_cast<uint8_t>(began.reason), origin);
}
extern "C" void atto_source_mail_wait_v1(const uint8_t *sites, uint64_t row) {
    auto *main = active_task || active_actor ? nullptr : current();
    if (auto *wait = main ? &main->mail_wait : active_task && active_task->home ? &active_task->wait : nullptr)
        wait->said = {sites, row};
}
// The statement behind this call, as MailEvent::site. The caller's image then
// says which list the row belongs to. mailbox_mutex is held.
static uint64_t mail_calling_site(OresSourceRootContextV1 &context) {
    const auto *image = mail_site.sites && context.config.actor_events >= 0 ? mail_caller(context) : nullptr;
    return image ? mail_named_site_locked(*image, mail_site.sites, mail_site.row) : 0;
}
#endif
// Records what the calling actor did, or main and its tasks. mailbox_mutex is held.
static void mail_sender_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] MailEventKind kind,
                              [[maybe_unused]] int64_t peer) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    mail_event(context, current_mail() ? active_task->home : active_actor ? active_actor->actor : nullptr,
               mail_caller(context), kind, peer, 0,
               mail_calling_site(context));
#endif
}
// `values` are the arguments of an actor that was reserved without them.
static void mail_start(OresSourceRootContextV1 &context, LocalActor &actor, std::vector<ores::source_transfer::FrozenValue> *values) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (actor.mail->life.given_up() || actor.mail->life.ended())
        return; // the program ends
    --context.mail_unspawned;
    actor.mail->life.spawn(actor.mail->stopping);
    mail_sender_event(context, MailEventKind::spawn, actor.id);
    if (values) {
        actor.init_values = std::move(*values);
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
        mail_key_code_locked(context, actor);
#endif
    }
    ATTO_BOUNDARY_LIFE(*actor.mail, spawn(actor.mail->name, actor.mail->stopping));
    actor.mail->start_counted = true;
    ++context.mail_outstanding;
    ATTO_SCHEDULE_RECORD("G %lld %lld", (long long)(active_task ? active_task->id : 0), (long long)actor.id);
    mail_kick_locked(context, actor);
}
extern "C" int32_t ores_source_mail_spawn(uint64_t index, const int64_t *args, uint64_t count,
                                          const OresSourceValueAccessV2 *access, uint64_t workers, int64_t *out) {
    return ores_source_mail_spawn_bounded(index, args, count, access, workers, mail_capacity, out);
}
extern "C" int32_t ores_source_mail_spawn_bounded(uint64_t index, const int64_t *args, uint64_t count,
                                                  const OresSourceValueAccessV2 *access, uint64_t workers,
                                                  uint64_t capacity, int64_t *out) {
    if (!capacity || capacity > 1024) return ORES_SOURCE_OP_DENIED;
    ATTO_MAIL_SITE_USE();
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    std::vector<ores::source_transfer::FrozenValue> values;
    const auto *image = context ? mail_caller(*context) : nullptr;
    if (!image || !out || pending->kind != PendingKind::none || index >= image->descriptors.size() ||
        !mail_init_values(*image->descriptors[index], args, count, access, values))
        return ORES_SOURCE_OP_DENIED;
    LocalActor *actor = nullptr;
    if (const auto status = mail_reserve(*context, caller, index, workers, actor, std::move(values)); status != ORES_SOURCE_OP_OK)
        return status;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        actor->mail->capacity = capacity;
    }
    mail_start(*context, *actor, nullptr);
    *out = actor->id;
    return ORES_SOURCE_OP_OK;
}
static LocalActor *mail_target(OresSourceRootContextV1 &context, int64_t id) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.actors.find(id);
    return found == context.actors.end() || !found->second.mail || found->second.mail->lane ? nullptr : &found->second;
}
static bool mail_startable(OresSourceRootContextV1 &context, const LocalActor &actor) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    // When the program ends it gives every slot up, also one that is about to start.
    return context.retiring || (!actor.mail->life.spawned() && !actor.mail->life.given_up());
}
// A slot is an actor whose mailbox is open and whose start is still to come.
extern "C" int32_t ores_source_mail_reserve(uint64_t index, int64_t *out) {
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    const auto *image = context ? mail_caller(*context) : nullptr;
    if (!image || !out || pending->kind != PendingKind::none || index >= image->descriptors.size())
        return ORES_SOURCE_OP_DENIED;
    LocalActor *actor = nullptr;
    if (const auto status = mail_reserve(*context, caller, index, false, actor); status != ORES_SOURCE_OP_OK)
        return status;
    *out = actor->id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_start(int64_t id, const int64_t *args, uint64_t count, const OresSourceValueAccessV2 *access) {
    ATTO_MAIL_SITE_USE();
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    auto *actor = context && pending->kind == PendingKind::none ? mail_target(*context, id) : nullptr;
    const auto *descriptor = actor ? mail_caller(*context)->find(actor->mail->type) : nullptr;
    std::vector<ores::source_transfer::FrozenValue> values;
    if (!descriptor || !mail_startable(*context, *actor) ||
        !mail_init_values(*descriptor, args, count, access, values))
        return ORES_SOURCE_OP_DENIED;
    mail_start(*context, *actor, &values);
    return ORES_SOURCE_OP_OK;
}
// Leaving the slot's scope. A slot that was spawned is an ordinary actor.
extern "C" int32_t ores_source_mail_slot_drop(int64_t id) {
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    auto *actor = context ? mail_target(*context, id) : nullptr;
    if (!actor)
        return ORES_SOURCE_OP_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    mail_drop_slot_locked(*context, *actor);
    return ORES_SOURCE_OP_OK;
}
// Reserves room for one message, or says why the mailbox refuses it.
static bool mail_admit(OresSourceRootContextV1 &context, LocalActor &actor, uint64_t ordinal, int64_t payload,
                       const OresSourceValueAccessV2 *access, int64_t &sequence, Failure &refused, MailAnswer answer = {}) {
    auto &mail = *actor.mail;
    MailMessage message;
    message.ordinal = ordinal;
    const auto *caller = mail_caller(context);
    const auto *descriptor = caller->find(mail.type);
    message.type = caller->message_type(mail.type);
    if (!descriptor || ordinal >= descriptor->message_count ||
        !ores::source_transfer::freeze_owned(descriptor->messages[ordinal], access, payload, message.payload))
        return false;
    message.bytes = mail_bytes(message.payload);
    auto *const home = active_task ? active_task->home : nullptr;
    if (home && home->mail->hidden) {
        // It gets the answer that the running version got for the same send.
        const auto &twin = *home->mail->twin;
        const auto at = home->outbox.size();
        sequence = at < twin.size() ? static_cast<int64_t>(twin[at].message.sequence) : 0;
        home->outbox.push_back({&actor, std::move(message)});
        return true;
    }
    const auto most = context.config.actor_mailbox_bytes;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (mail.life.ended() || mail.life.given_up())
            refused = {ORES_SOURCE_SEND_TERMINATED, "TERMINATED: actor " + mail.name + " has ended"};
        else if (mail.stopping)
            refused = {ORES_SOURCE_SEND_CLOSED, "CLOSED: actor " + mail.name + " is stopping"};
        else if (!mail_readable(message, mail.route.message_type(mail.type)))
            refused = {ORES_SOURCE_SEND_CLOSED, "CLOSED: actor " + mail.name + " does not take this version of the message"};
        else if (!mail_readable_now_locked(mail, message))
            refused = {ORES_SOURCE_SEND_FULL, "FULL: actor " + mail.name + " does not take this message yet"};
        else if (mail.inbox.size() + mail.reserved >= mail.capacity || (most && message.bytes > most - mail.waiting_bytes)) {
            refused = {ORES_SOURCE_SEND_FULL, "FULL: mailbox of actor " + mail.name + " is full"};
            if (most && message.bytes > most) {
                refused.code = ORES_SOURCE_SEND_QUOTA;
                refused.message = "FULL: a message of " + std::to_string(message.bytes) + " bytes never fits in the mailbox of actor " +
                                  mail.name + ", which takes " + std::to_string(most);
            }
            mail_sender_event(context, MailEventKind::mailbox_pressure, actor.id);
        } else {
            message.sequence = mail.next_sequence++;
            message.answer = std::move(answer);
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
            message.image = mail_caller(context);
            message.site = mail_calling_site(context);
#endif
            sequence = static_cast<int64_t>(message.sequence);
            ATTO_SCHEDULE_RECORD("S %lld %lld %lld %llu 0", (long long)(active_task ? active_task->id : 0),
                                 (long long)actor.id, (long long)sequence, (unsigned long long)ordinal);
            ++mail.outstanding;
            mail.waiting_bytes += message.bytes;
            ++context.mail_outstanding;
            if (auto *sender = current_mail() ? active_task->home : active_actor ? active_actor->actor : nullptr) {
                ++mail.reserved;
                sender->outbox.push_back({&actor, std::move(message)});
            } else {
                ATTO_SCHEDULE_RECORD("P %lld %lld", (long long)actor.id, (long long)sequence);
                mail_event(context, nullptr, mail_image_of(message), MailEventKind::send, actor.id, message.sequence, mail_site_of(message));
                mail.inbox.push_back(std::move(message));
                mail_kick_locked(context, actor);
            }
            return true;
        }
        ATTO_SCHEDULE_RECORD("S %lld %lld -1 %llu %lld", (long long)(active_task ? active_task->id : 0),
                             (long long)actor.id, (unsigned long long)ordinal, (long long)refused.code);
    }
    if (home)
        mail_sample_drop(context, *home->mail);
    wipe(message.payload);
    return true;
}
extern "C" int32_t ores_source_mail_send(int64_t id, uint64_t ordinal, int64_t payload,
                                         const OresSourceValueAccessV2 *access, int64_t *out, OresSourceErrorV1 *error) {
    ATTO_MAIL_SITE_USE();
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    if (!context || !out || !error || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto *actor = mail_target(*context, id);
    Failure refused;
    if (!actor || !mail_admit(*context, *actor, ordinal, payload, access, *out, refused))
        return ORES_SOURCE_OP_DENIED;
    return refused.code ? failure(refused, error) : ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_mail_request_v1(int64_t id, uint64_t ordinal, int64_t payload, const OresSourceValueAccessV2 *access,
                                               const OresSourceValueLayoutV2 *reply, uint64_t limited, int64_t timeout_ms, int64_t *out) {
    ATTO_MAIL_SITE_USE();
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    if (!context || !reply || !out || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    auto *const actor = mail_target(*context, id);
    if (!actor)
        return ORES_SOURCE_OP_DENIED;
    auto request = std::make_unique<Request>();
    auto &bound = *request;
    bound.caller_task = caller;
    bound.actor = id;
    bound.reply_layout = reply;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        if (context->requests.size() >= max_handles)
            return ORES_SOURCE_OP_DENIED;
        *out = bound.id = context->new_handle();
        context->requests.emplace(bound.id, std::move(request));
        if (!admit_deadline(*context, bound, limited ? std::optional<int64_t>(timeout_ms) : std::nullopt))
            return ORES_SOURCE_OP_OK;
    }
    // Nobody but this turn knows the request yet, and it cannot be answered
    // before its message is in the mailbox.
    Failure refused;
    int64_t sequence = 0;
    MailAnswer answer(*context, bound.id);
    if (!mail_admit(*context, *actor, ordinal, payload, access, sequence, refused, std::move(answer)))
        return ORES_SOURCE_OP_DENIED;
    if (refused.code) {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        fail_request(*context, bound, ORES_SOURCE_REQUEST_SEND_ERROR, std::move(refused));
    }
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_mail_reply_v1(int64_t value, const OresSourceValueLayoutV2 *layout, const OresSourceValueAccessV2 *access,
                                             OresSourceErrorV1 *error) {
    auto *const mail = current_mail();
    if (!mail || !layout || !error)
        return ORES_SOURCE_OP_DENIED;
    const auto frame = mail->frames.find(active_task->id);
    if (frame == mail->frames.end() || frame->second.role != MailRole::receive)
        return ORES_SOURCE_OP_DENIED;
    if (frame->second.reply)
        return failure(io_failure(EALREADY, "reply already staged"), error);
    ores::source_transfer::FrozenValue frozen;
    if (!ores::source_transfer::freeze_owned(*layout, access, value, frozen))
        return ORES_SOURCE_OP_DENIED;
    frame->second.reply = std::move(frozen);
    return ORES_SOURCE_OP_OK;
}
// A target list is the text "actor:message,actor:message,...".
static bool mail_next_target(std::string_view &entries, int64_t &actor, uint64_t &ordinal) {
    const auto *end = entries.data() + entries.size();
    const auto [colon, first] = std::from_chars(entries.data(), end, actor);
    if (first != std::errc{} || colon == end || *colon != ':')
        return false;
    const auto [comma, second] = std::from_chars(colon + 1, end, ordinal);
    if (second != std::errc{} || comma == end || *comma != ',')
        return false;
    entries.remove_prefix(static_cast<size_t>(comma + 1 - entries.data()));
    return true;
}
static bool mail_text(int64_t value, std::string_view &text) {
    const char *data = nullptr;
    size_t bytes = 0;
    if (!ores_string_region_view(value, &data, &bytes))
        return false;
    text = {data, bytes};
    return true;
}
// 0 for a valid list, else one more than the TargetsError variant.
extern "C" int32_t ores_source_mail_targets(int64_t list, int64_t limit, int64_t *out) {
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    std::string_view entries;
    if (!context || !out || !mail_text(list, entries))
        return ORES_SOURCE_OP_DENIED;
    enum : int64_t { valid, duplicate, invalid, too_many };
    constexpr int64_t most = 256;
    std::set<int64_t> known;
    int64_t actor = 0;
    uint64_t ordinal = 0;
    *out = limit < 0 || limit > most ? too_many : valid;
    while (*out == valid && !entries.empty()) {
        if (!mail_next_target(entries, actor, ordinal))
            return ORES_SOURCE_OP_DENIED;
        if (!mail_target(*context, actor))
            *out = invalid;
        else if (!known.insert(actor).second)
            *out = duplicate;
        else if (known.size() > static_cast<size_t>(limit))
            *out = too_many;
    }
    return ORES_SOURCE_OP_OK;
}
// Tries every target in order. The report has one DeliveryStatus digit each.
extern "C" int32_t ores_source_mail_broadcast(int64_t list, int64_t payload, const OresSourceValueAccessV2 *access, int64_t *out) {
    ATTO_MAIL_SITE_USE();
    int64_t caller = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller, pending, true);
    std::string_view view;
    if (!context || !out || !current_mail() || pending->kind != PendingKind::none || !mail_text(list, view))
        return ORES_SOURCE_OP_DENIED;
    std::string report;
    int64_t id = 0, sequence = 0;
    uint64_t ordinal = 0;
    while (!view.empty()) {
        Failure refused;
        LocalActor *actor = nullptr;
        if (!mail_next_target(view, id, ordinal) || !(actor = mail_target(*context, id)) ||
            !mail_admit(*context, *actor, ordinal, payload, access, sequence, refused))
            return ORES_SOURCE_OP_DENIED;
        report += refused.code == ORES_SOURCE_SEND_FULL ? '1'
            : refused.code == ORES_SOURCE_SEND_CLOSED ? '2'
            : refused.code == ORES_SOURCE_SEND_TERMINATED ? '3' : '0';
    }
    *out = publish_string(report);
    return *out ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
// what: 0 the status at an index, 1 the count, 2 the admitted count.
extern "C" int32_t ores_source_mail_report(int64_t report, uint64_t what, int64_t index, int64_t *out) {
    std::string_view statuses;
    if (!out || what > 2 || !mail_text(report, statuses))
        return ORES_SOURCE_OP_DENIED;
    if (what == 1)
        *out = static_cast<int64_t>(statuses.size());
    else if (what == 2)
        *out = std::count(statuses.begin(), statuses.end(), '0');
    else if (index < 0 || static_cast<size_t>(index) >= statuses.size())
        return ORES_SOURCE_OP_DENIED;
    else
        *out = statuses[static_cast<size_t>(index)] - '0';
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_restarted(int64_t *out) {
    auto *mail = current_mail();
    if (!mail || !out || !mail->life.starts())
        return ORES_SOURCE_OP_DENIED;
    *out = mail->restarted;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_commit(int64_t status) {
    // A parked wait commits as it parks, and a denied one ends the receive.
    if (status != ORES_SOURCE_AWAIT_PARKED && status != ORES_SOURCE_AWAIT_DENIED && current_mail()) {
        if (!mail_fits(*current_mail()))
            return ORES_SOURCE_AWAIT_DENIED;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
        mail_trace_arrays(*current_mail(), active_task->id); // the commit forgets what changed
#endif
        mail_commit(*active_task->owner, *active_task->home);
    }
    return static_cast<int32_t>(status);
}
extern "C" int32_t ores_source_mail_state_get(uint64_t field, int64_t *out) {
    auto *mail = current_mail();
    if (!mail || !out)
        return ORES_SOURCE_OP_DENIED;
    // Inside a migration block this reads the old version's state.
    const auto *move = mail->move.get();
    if (move) {
        if (field >= move->plan.read.size())
            return ORES_SOURCE_OP_DENIED;
        field = move->plan.read[field];
    }
    const auto &memory = move ? *move->old : *mail->memory;
    if (field >= memory.fields() || mail_is_array(mail->code.descriptor->state_kinds[field]))
        return ORES_SOURCE_OP_DENIED;
    const bool text = mail->code.descriptor->state_kinds[field] == ORES_SOURCE_MAIL_STATE_TEXT;
    if (!move)
        ATTO_SCHEDULE_RECORD("R %lld %llu %lld", (long long)active_task->id, (unsigned long long)field,
                             (long long)mail_digest(text, memory.number(field), text ? memory.text(field) : std::string_view{}));
    if (!text) {
        *out = memory.number(field);
        return ORES_SOURCE_OP_OK;
    }
    *out = publish_string(memory.text(field));
    return *out ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t ores_source_mail_state_arrays(uint64_t count, int64_t *out_region, int64_t *out_tokens) {
    const auto *mail = current_mail();
    if (!mail || !mail->arrays || mail->arrays->size() != count || !out_region || !out_tokens)
        return ORES_SOURCE_OP_DENIED;
    mail->arrays->attach(out_region, out_tokens);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_state_touch(uint64_t first, uint64_t count) {
    auto *mail = current_mail();
    if (!mail || !mail->arrays || first > mail->arrays->size() || count > mail->arrays->size() - first)
        return ORES_SOURCE_OP_DENIED;
    for (uint64_t i = first; i < first + count; ++i)
        if (!mail->arrays->touch(i))
            return ORES_SOURCE_OP_DENIED;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_state_assign(uint64_t array, int64_t region, int64_t token) {
    auto *mail = current_mail();
    if (!mail || !mail->arrays || array >= mail->arrays->size() || !region || !token)
        return ORES_SOURCE_OP_DENIED;
    auto *source = reinterpret_cast<OresNativeIntArrayRegion *>(static_cast<uintptr_t>(region));
    return mail->arrays->assign(array, source, static_cast<uint64_t>(token)) ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t atto_source_mail_output_v1(uint64_t kind, int64_t value) {
    auto *mail = current_mail();
    // Only a receive has a message that the output can be saved with.
    if (!mail || !mail->lane || !mail_past_start(*mail) || mail->move || mail->lane->outputs.size() == mail_outputs)
        return ORES_SOURCE_OP_DENIED;
    std::string_view text;
    if (kind == ORES_SOURCE_MAIL_STATE_TEXT ? !mail_text(value, text)
                                            : kind != ORES_SOURCE_MAIL_STATE_INT && (kind != ORES_SOURCE_MAIL_STATE_BOOL || value < 0 || value > 1))
        return ORES_SOURCE_OP_DENIED;
    mail->lane->outputs.push_back({kind, kind == ORES_SOURCE_MAIL_STATE_TEXT ? 0 : value, std::string(text)});
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t ores_source_mail_state_set(uint64_t field, int64_t value) {
    auto *mail = current_mail();
    if (!mail)
        return ORES_SOURCE_OP_DENIED;
    // ... and this writes the new version's.
    if (const auto *move = mail->move.get()) {
        if (field >= move->plan.write.size())
            return ORES_SOURCE_OP_DENIED;
        field = move->plan.write[field];
    }
    if (field >= mail->memory->fields())
        return ORES_SOURCE_OP_DENIED;
    const auto kind = (mail->move ? mail->move->to : mail->code).descriptor->state_kinds[field];
    if (mail_is_array(kind)) {
        // Only a migration block does this. The value is the cell of the old array.
        if (!mail->move || value < 0 || static_cast<uint64_t>(value) >= mail->move->plan.read.size())
            return ORES_SOURCE_OP_DENIED;
        return mail_carry_array(*mail, mail->move->plan.read[static_cast<size_t>(value)], field) ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
    }
    if (kind != ORES_SOURCE_MAIL_STATE_TEXT) {
        if (kind == ORES_SOURCE_MAIL_STATE_BOOL && value != 0 && value != 1)
            return ORES_SOURCE_OP_DENIED;
        mail->memory->set_number(field, value);
        ATTO_SCHEDULE_RECORD("W %lld %llu %lld", (long long)active_task->id, (unsigned long long)field, (long long)value);
        return ORES_SOURCE_OP_OK;
    }
    const char *data = nullptr;
    size_t bytes = 0;
    if (!ores_string_region_view(value, &data, &bytes))
        return ORES_SOURCE_OP_DENIED;
    if (!mail->memory->set_text(field, {data, bytes}))
        return ORES_SOURCE_OP_DENIED;
    ATTO_SCHEDULE_RECORD("W %lld %llu %lld", (long long)active_task->id, (unsigned long long)field,
                         (long long)mail_digest(true, 0, mail->memory->text(field)));
    return ORES_SOURCE_OP_OK;
}
