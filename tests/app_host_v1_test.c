/* A host program for tests/fixtures/app-host-v1/screens.atto. */
#include "oreslang/runtime/AttoAppHostV1.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int checks;
#define CHECK(condition) (++checks, (condition) ? (void)0 : failed(#condition, __LINE__))
static char heard[1 << 22];
static size_t heard_size;
static void failed(const char *what, int line) {
    fprintf(stderr, "FAIL line %d: %s\nheard:\n%.*s\n", line, what, (int)(heard_size > 2000 ? 2000 : heard_size), heard);
    exit(1);
}
static int64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
/* As the main loop of an app does it: wait until there is something, and take it all. */
static int hear(int fd, int wait_ms) { /* 0: nothing came, 1: text, 2: the end */
    struct pollfd watched = {fd, POLLIN, 0};
    if (poll(&watched, 1, wait_ms) <= 0) return 0;
    for (int got = 0;;) {
        const ssize_t count = read(fd, heard + heard_size, sizeof heard - 1 - heard_size);
        if (count > 0) { heard_size += (size_t)count; heard[heard_size] = 0; got = 1; continue; }
        if (count == 0) return 2;
        if (errno == EINTR) continue;
        CHECK(errno == EAGAIN);
        return got;
    }
}
static void until(int fd, const char *text) {
    for (const int64_t limit = now_ms() + 30000; !strstr(heard, text); hear(fd, 100)) CHECK(now_ms() < limit);
}
static void to_end(int fd) {
    for (const int64_t limit = now_ms() + 30000; hear(fd, 100) != 2;) CHECK(now_ms() < limit);
}
static void forget(void) { heard_size = 0; heard[0] = 0; }
static AttoAppV1 *start(const char *carriers) {
    const char *arguments[] = {"--carriers", carriers, "--"};
    AttoAppV1 *app = NULL;
    char error[200];
    forget();
    const int32_t status = atto_app_start_v1(3, arguments, &app, error, sizeof error);
    if (status) fprintf(stderr, "start: %d %s\n", status, error);
    CHECK(status == 0 && app);
    until(atto_app_output_v1(app), "ready\n");
    return app;
}
static void say(AttoAppV1 *app, const char *text) {
    CHECK(atto_app_write_v1(app, text, strlen(text)) == (int64_t)strlen(text));
}
static void finish(AttoAppV1 *app, int expected) {
    int32_t code = -1;
    CHECK(atto_app_wait_v1(app, 30000, &code) == 1);
    if (code != expected) fprintf(stderr, "exit code %d\n", code);
    CHECK(code == expected);
    CHECK(atto_app_close_v1(app) == 0);
}
static volatile sig_atomic_t signals_seen;
static void seen(int signal) { (void)signal; ++signals_seen; }
static int descriptors(void) {
    int open = 0;
    for (int fd = 0; fd < 1024; ++fd) open += fcntl(fd, F_GETFD) >= 0;
    return open;
}

/* The guest is tests/fixtures/app-host-v1/files.atto. The app names a folder for its files,
 * which is not the working folder. */
static int files(const char *carriers) {
    char folder[] = "/tmp/atto-app-folder-XXXXXX", inside[64], outside[64], file[64], error[200];
    CHECK(mkdtemp(folder));
    snprintf(inside, sizeof inside, "%s/inside", folder);
    snprintf(outside, sizeof outside, "%s/notes.txt", folder);
    snprintf(file, sizeof file, "%s/notes.txt", inside);
    CHECK(mkdir(inside, 0700) == 0);
    const char *paths[] = {outside, file}, *lines[] = {"outside\n", "first\ninside\n"};
    for (int i = 0; i < 2; ++i) {
        FILE *out = fopen(paths[i], "w");
        CHECK(out && fputs(lines[i], out) >= 0 && fclose(out) == 0);
    }
    const struct { const char *folder, *allow, *expected; } cases[] = {
        {inside, "--allow-read=notes.txt", "read inside\nrefused\nrefused\n"},
        {folder, "--allow-read=notes.txt", "read outside\nrefused\nread outside\n"},
        {inside, "--allow-read=other.txt", "refused\nrefused\nrefused\n"},
        {NULL, "--allow-read=notes.txt", "refused\nrefused\nrefused\n"}, /* the working folder */
    };
    AttoAppV1 *app = NULL;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const char *all[] = {"--folder", cases[i].folder, "--carriers", carriers, cases[i].allow, "--", outside};
        const int skip = cases[i].folder ? 0 : 2;
        forget();
        CHECK(atto_app_start_v1(7 - skip, all + skip, &app, error, sizeof error) == 0);
        to_end(atto_app_output_v1(app));
        finish(app, 0);
        CHECK(strcmp(heard, cases[i].expected) == 0);
    }
    /* Folders that are refused. */
    const struct { const char *folder; int status; } wrong[] = {
        {"inside", EINVAL}, {"", EINVAL}, {file, ENOTDIR}, {"/tmp/atto-app-folder-none/x", ENOENT}};
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
        const char *all[] = {"--folder", wrong[i].folder};
        CHECK(atto_app_start_v1(2, all, &app, error, sizeof error) == wrong[i].status && !app && strstr(error, "folder"));
    }
    const char *alone[] = {"--folder"}, *late[] = {"--carriers", "1", "--folder", inside};
    CHECK(atto_app_start_v1(1, alone, &app, error, sizeof error) == EINVAL && !app && strstr(error, "folder"));
    CHECK(atto_app_start_v1(4, late, &app, error, sizeof error) == EINVAL && !app);
    CHECK(unlink(file) == 0 && unlink(outside) == 0 && rmdir(inside) == 0 && rmdir(folder) == 0);
    printf("PASS app files: %d checks\n", checks);
    return 0;
}

int main(int count, char **arguments) {
    if (count > 2) return files(arguments[1]);
    const char *carriers = count > 1 ? arguments[1] : "2";
    /* The app has handlers of its own, and its streams are as they were. */
    struct sigaction action = {0};
    action.sa_handler = seen;
    CHECK(sigaction(SIGTERM, &action, NULL) == 0 && sigaction(SIGPIPE, &action, NULL) == 0);
    const int flags[3] = {fcntl(0, F_GETFL), fcntl(1, F_GETFL), fcntl(2, F_GETFL)};
    sigset_t before, after;
    pthread_sigmask(SIG_SETMASK, NULL, &before);

    /* Two screens with an actor each, and one of them opened again. */
    AttoAppV1 *app = start(carriers);
    say(app, "a\nb");
    say(app, "c\nsettings\nsettings\n"); /* a line may come in parts */
    until(atto_app_output_v1(app), "list 2 bc\n");
    until(atto_app_output_v1(app), "settings 2 牛\n");
    say(app, "reopen\nsettings\n");
    until(atto_app_output_v1(app), "log closing settings\n");
    until(atto_app_output_v1(app), "settings 1 牛\n");

    /* One at a time; signals go to the app; nothing of it was changed. */
    AttoAppV1 *second = NULL;
    CHECK(atto_app_start_v1(0, NULL, &second, NULL, 0) == EBUSY && !second);
    CHECK(atto_app_close_v1(app) == EBUSY && atto_app_wait_v1(app, 0, NULL) == 0);
    kill(getpid(), SIGTERM);
    for (int i = 0; i < 100 && !signals_seen; ++i) usleep(10000);
    CHECK(signals_seen == 1);
    forget();
    say(app, "x\n");
    until(atto_app_output_v1(app), "list 3 x\n");
    pthread_sigmask(SIG_SETMASK, NULL, &after);
    for (int signal = 1; signal < 32; ++signal) CHECK(sigismember(&before, signal) == sigismember(&after, signal));
    for (int fd = 0; fd < 3; ++fd) CHECK(fcntl(fd, F_GETFL) == flags[fd]);
    struct sigaction now;
    CHECK(sigaction(SIGPIPE, NULL, &now) == 0 && now.sa_handler == seen);

    /* The end of the input is an ordinary end. */
    CHECK(atto_app_finish_input_v1(app) == 0);
    to_end(atto_app_output_v1(app));
    CHECK(strstr(heard, "log closed\n"));
    int32_t code = -1;
    CHECK(atto_app_wait_v1(app, 30000, &code) == 1 && code == 0);
    CHECK(atto_app_write_v1(app, "late\n", 5) == -EPIPE && signals_seen == 1); /* and no SIGPIPE */
    CHECK(atto_app_close_v1(app) == 0);

    /* A stop runs the cleanup. */
    app = start(carriers);
    atto_app_stop_v1(app);
    to_end(atto_app_output_v1(app));
    finish(app, 143);

    /* A failure of the guest is reported, and ends only the guest. */
    app = start(carriers);
    say(app, "fail\n");
    to_end(atto_app_output_v1(app));
    forget();
    to_end(atto_app_errors_v1(app));
    CHECK(strstr(heard, "source root failed"));
    finish(app, 1);

    /* An option that is refused. */
    const char *wrong[] = {"--carriers", "0"};
    char error[200];
    CHECK(atto_app_start_v1(2, wrong, &app, error, sizeof error) == EINVAL && !app && strstr(error, "carrier"));

    /* A full input takes what fits and never waits. What was taken arrives. */
    app = start(carriers);
    char lines[4096];
    memset(lines, 'y', sizeof lines);
    lines[sizeof lines - 1] = '\n';
    const int64_t limit = now_ms() + 30000;
    int64_t taken = 0;
    int full = 0;
    while (taken < 512 * 1024) {
        const size_t at = (size_t)(taken % (int64_t)sizeof lines);
        const int64_t count_taken = atto_app_write_v1(app, lines + at, sizeof lines - at);
        CHECK(count_taken >= 0 && now_ms() < limit);
        taken += count_taken;
        if (!count_taken) {
            ++full;
            struct pollfd room = {atto_app_input_v1(app), POLLOUT, 0};
            hear(atto_app_output_v1(app), 0);
            forget();
            poll(&room, 1, 50);
        }
    }
    CHECK(full);
    CHECK(atto_app_finish_input_v1(app) == 0);
    to_end(atto_app_output_v1(app));
    finish(app, 0);

    /* Started again and again, as when a phone closes and opens the app. */
    const int open = descriptors();
    for (int i = 0; i < 30; ++i) {
        app = start(carriers);
        say(app, "settings\na\n");
        if (i % 3 == 0) until(atto_app_output_v1(app), "list 1 a\n");
        if (i % 2) atto_app_stop_v1(app);
        else CHECK(atto_app_finish_input_v1(app) == 0);
        finish(app, i % 2 ? 143 : 0);
    }
    CHECK(descriptors() == open);
    printf("PASS app host: %d checks\n", checks);
    return 0;
}
