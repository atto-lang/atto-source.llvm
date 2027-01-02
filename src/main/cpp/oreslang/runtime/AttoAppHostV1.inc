// The host of an Atto process inside another program, included by
// NativeSourceRootV1.cpp in place of `main`. See AttoAppHostV1.h.
#include "AttoAppHostV1.h"
#include <sys/socket.h>
#include <system_error>

static_assert(!ATTO_SOURCE_ACTOR_UPGRADE, "a program inside an app loads no code");

struct AttoAppV1 {
    std::unique_ptr<OresSourceRootContextV1> context;
    std::array<int, 3> guest{-1, -1, -1}, host{-1, -1, -1}; // input, output, errors
    std::mutex mutex;
    std::condition_variable changed;
    bool ended = false;
    int exit_code = 1;
    pthread_t thread{};

    ~AttoAppV1() {
        close_ends(guest);
        close_ends(host);
    }
    static void close_ends(std::array<int, 3> &ends) {
        for (int &fd : ends)
            if (fd >= 0)
                (void)::close(std::exchange(fd, -1));
    }
};
namespace {
std::atomic<bool> app_exists{false};

[[noreturn]] void app_refuse(const char *what) { throw std::system_error(errno, std::generic_category(), what); }
void app_private(int fd, bool nonblocking) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || (nonblocking && fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0))
        app_refuse("the endpoints of an Atto process");
}
void app_endpoints(AttoAppV1 &app) {
    int input[2], output[2];
    // A socket, because a write to it can be told not to raise SIGPIPE.
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, input) < 0)
        app_refuse("the input of an Atto process");
    app.guest[0] = input[0];
    app.host[0] = input[1];
#ifdef SO_NOSIGPIPE
    const int on = 1;
    if (::setsockopt(app.host[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on) < 0)
        app_refuse("the input of an Atto process");
#endif
    for (const size_t i : {1, 2}) {
        if (::pipe(output) < 0)
            app_refuse("the output of an Atto process");
        app.host[i] = output[0];
        app.guest[i] = output[1];
    }
    for (const size_t i : {0, 1, 2}) {
        app_private(app.guest[i], true);
        app_private(app.host[i], true);
    }
}
// Signals that say nothing about this thread belong to the app. The carriers
// inherit this from the thread that starts them. SIGPIPE stays blocked too, so a
// write to a closed endpoint only returns EPIPE.
void app_block_signals() {
    sigset_t blocked;
    require(sigfillset(&blocked) == 0);
    for (const int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS})
        require(sigdelset(&blocked, signal) == 0);
    require(pthread_sigmask(SIG_BLOCK, &blocked, nullptr) == 0);
}
// An app has no useful working folder, and another library may change it. So the app names
// the folder for the guest's files.
std::string app_folder(const char *path) {
    if (!path || path[0] != '/')
        throw std::runtime_error("--folder needs an absolute path");
    const std::unique_ptr<char, decltype(&std::free)> real(::realpath(path, nullptr), &std::free);
    if (!real)
        app_refuse("the folder of an Atto process");
    struct stat what;
    if (::stat(real.get(), &what) < 0)
        app_refuse("the folder of an Atto process");
    if (!S_ISDIR(what.st_mode)) {
        errno = ENOTDIR;
        app_refuse("the folder of an Atto process");
    }
    return real.get();
}
void *app_main(void *raw) {
    auto &app = *static_cast<AttoAppV1 *>(raw);
    app_block_signals();
    int exit_code = 1;
    try {
        exit_code = run(*app.context);
    } catch (const std::exception &error) {
        const auto message = std::string("Atto native source launcher: ") + error.what() + "\n";
        (void)!::write(app.guest[2], message.data(), message.size());
    }
    const std::lock_guard<std::mutex> lock(app.mutex);
    AttoAppV1::close_ends(app.guest); // the app reads the end of both outputs
    app.exit_code = exit_code;
    app.ended = true;
    app.changed.notify_all();
    return nullptr;
}
} // namespace

extern "C" {
int32_t atto_app_start_v1(int32_t count, const char *const *arguments, AttoAppV1 **out, char *error, size_t error_bytes) {
    if (count < 0 || count > 1024 || (count && !arguments) || !out || (error_bytes && !error))
        return EINVAL;
    *out = nullptr;
    if (error_bytes)
        *error = 0;
    if (app_exists.exchange(true))
        return EBUSY;
    int status = EINVAL;
    try {
        const bool has_folder = count && arguments[0] && std::string_view(arguments[0]) == "--folder";
        std::string folder = has_folder ? app_folder(count > 1 ? arguments[1] : nullptr) : working_folder();
        std::vector<std::string> copies{"atto-app"};
        copies.insert(copies.end(), arguments + (has_folder ? 2 : 0), arguments + count);
        std::vector<char *> values;
        for (auto &copy : copies)
            values.push_back(copy.data());
        values.push_back(nullptr);
        auto app = std::make_unique<AttoAppV1>();
        app->context = std::make_unique<OresSourceRootContextV1>(options(static_cast<int>(copies.size()), values.data(), std::move(folder)));
#if defined(ATTO_SOURCE_FILES) && ATTO_SOURCE_FILES
        open_files(*app->context);
#endif
#if defined(ATTO_SOURCE_ENV) && ATTO_SOURCE_ENV
        open_environment(app->context->config.env);
#endif
        app_endpoints(*app);
        app->context->stdio = app->guest;
        pthread_attr_t attributes;
        require(pthread_attr_init(&attributes) == 0 && pthread_attr_setstacksize(&attributes, 1 << 20) == 0);
        status = pthread_create(&app->thread, &attributes, app_main, app.get());
        require(pthread_attr_destroy(&attributes) == 0);
        if (status) {
            errno = status;
            app_refuse("the thread of an Atto process");
        }
        *out = app.release();
        return 0;
    } catch (const std::system_error &failure) {
        status = failure.code().value();
        if (error_bytes)
            std::snprintf(error, error_bytes, "%s", failure.what());
    } catch (const std::bad_alloc &) {
        status = ENOMEM;
    } catch (const std::exception &failure) {
        if (error_bytes)
            std::snprintf(error, error_bytes, "%s", failure.what());
    }
    app_exists.store(false);
    return status;
}
int32_t atto_app_output_v1(const AttoAppV1 *app) { return app ? app->host[1] : -1; }
int32_t atto_app_errors_v1(const AttoAppV1 *app) { return app ? app->host[2] : -1; }
int32_t atto_app_input_v1(const AttoAppV1 *app) { return app ? app->host[0] : -1; }
int64_t atto_app_write_v1(AttoAppV1 *app, const void *bytes, size_t size) {
    if (!app || (size && !bytes))
        return -EINVAL;
    if (!size)
        return 0;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0; // SO_NOSIGPIPE is set instead
#endif
    for (;;) {
        const auto count = ::send(app->host[0], bytes, std::min<size_t>(size, 1 << 20), flags);
        if (count >= 0)
            return count;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)
            return 0;
        if (errno != EINTR)
            return errno == ECONNRESET ? -EPIPE : -errno;
    }
}
int32_t atto_app_finish_input_v1(AttoAppV1 *app) {
    if (!app)
        return EINVAL;
    return ::shutdown(app->host[0], SHUT_WR) == 0 || errno == ENOTCONN ? 0 : errno;
}
void atto_app_stop_v1(AttoAppV1 *app) {
    if (!app)
        return;
    const std::lock_guard<std::mutex> lock(app->context->finish_mutex); // the host thread sees it or sleeps already
    app->context->host_stop.store(SIGTERM, std::memory_order_release);
    app->context->finished.notify_all();
}
int32_t atto_app_wait_v1(AttoAppV1 *app, int64_t wait_ms, int32_t *exit_code) {
    if (!app)
        return 0;
    std::unique_lock<std::mutex> lock(app->mutex);
    const auto ended = [&] { return app->ended; };
    // A condition variable adds the wait to the clock: a week is as good as longer.
    if (wait_ms < 0)
        app->changed.wait(lock, ended);
    else if (!app->changed.wait_for(lock, std::chrono::milliseconds(std::min<int64_t>(wait_ms, 604800000)), ended))
        return 0;
    if (exit_code)
        *exit_code = app->exit_code;
    return 1;
}
int32_t atto_app_close_v1(AttoAppV1 *app) {
    if (!app)
        return EINVAL;
    {
        const std::lock_guard<std::mutex> lock(app->mutex);
        if (!app->ended)
            return EBUSY;
    }
    require(pthread_join(app->thread, nullptr) == 0);
    delete app;
    app_exists.store(false);
    return 0;
}
} // extern "C"
